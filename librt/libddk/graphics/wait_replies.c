/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * Wait requests that the protocol layer keeps until their late reply. There is
 * one kept request for each entry of the core's wait table, at the same index.
 * All storage is allocated at attach. Keeping a request copies it into its
 * place, and answering it frees that place again. Nothing allocates in between.
 */
#include "protocol_private.h"
#include <ddk/graphics/wait.h>
#include <os/syslog.h>
#include <stdlib.h>
#include <string.h>

/**
 * Largest payload of a wait request that can be kept. An encoded wait request
 * is 56 bytes: the 12-byte Gracht header, a 20-byte session reference, a 16-byte
 * object reference and an 8-byte deadline. A wait on jobs carries an 8-byte
 * request ID in place of the object reference, 48 bytes. A datagram socket link puts the
 * sender's address, at most 128 bytes, in front of the request in the same
 * payload. 256 bytes holds both. A longer request is refused with OS_EPROTOCOL.
 */
#define __KEPT_PAYLOAD_BYTES 256U

/**
 * Size of the place for one kept request. sizeof(struct gracht_message) is a
 * multiple of its alignment, and so is 256, so every place stays aligned.
 */
#define __KEPT_REQUEST_BYTES (sizeof(struct gracht_message) + __KEPT_PAYLOAD_BYTES)

enum __KeptState {
    __KeptFree,
    // Holds a request whose wait is registered in the core and not answered yet.
    __KeptHeld
};

/**
 * One place for a kept request.
 * Message: Points to __KEPT_REQUEST_BYTES bytes inside the storage block. It
 *          keeps this place for the life of the binding.
 */
struct __KeptRequest {
    enum __KeptState       State;
    struct gracht_message* Message;
};

/**
 * Service: The core whose wait indexes these places follow.
 * Requests: GraphicsWaitCapacity places, one per wait index.
 * Storage: One block that holds every place's message bytes.
 * HeldCount: Number of places in state Held.
 */
static struct __WaitReplies {
    struct GraphicsService* Service;
    struct __KeptRequest*   Requests;
    uint8_t*                Storage;
    uint32_t                Capacity;
    uint32_t                HeldCount;
} g_replies;

oserr_t
GraphicsWaitRepliesCreate(
    _In_ struct GraphicsService* service)
{
    uint32_t capacity = GraphicsWaitCapacity(service);
    uint32_t i;

    memset(&g_replies, 0, sizeof(g_replies));
    g_replies.Service = service;

    // A service without buffers has no waits, so it needs no storage.
    if (capacity == 0) {
        return OS_EOK;
    }
    g_replies.Requests = calloc(capacity, sizeof(*g_replies.Requests));
    g_replies.Storage = calloc(capacity, __KEPT_REQUEST_BYTES);
    if (g_replies.Requests == NULL || g_replies.Storage == NULL) {
        GraphicsWaitRepliesDestroy();
        return OS_EOOM;
    }
    for (i = 0; i < capacity; i++) {
        g_replies.Requests[i].Message =
            (struct gracht_message*)&g_replies.Storage[(size_t)i * __KEPT_REQUEST_BYTES];
    }
    g_replies.Capacity = capacity;
    return OS_EOK;
}

void
GraphicsWaitRepliesDestroy(void)
{
    if (g_replies.HeldCount != 0) {
        ERROR("graphics: freeing %u wait requests that were never answered", g_replies.HeldCount);
    }
    free(g_replies.Storage);
    free(g_replies.Requests);
    memset(&g_replies, 0, sizeof(g_replies));
}

bool
GraphicsWaitRequestFits(
    _In_ const struct gracht_message* message)
{
    return GRACHT_MESSAGE_DEFERRABLE_SIZE(message) <= __KEPT_REQUEST_BYTES;
}

oserr_t
GraphicsWaitRepliesKeep(
    _In_ struct gracht_message* message,
    _In_ uint32_t               waitIndex)
{
    struct __KeptRequest* kept;

    // The core hands out an index only while its entry is free, and the place
    // with that index is freed in the same step as the entry. So this check
    // fails only when that rule is broken, and then nothing is overwritten.
    if (waitIndex >= g_replies.Capacity || g_replies.Requests[waitIndex].State != __KeptFree) {
        ERROR("graphics: wait index %u has no free place for its request", waitIndex);
        return OS_EUNKNOWN;
    }

    // The size was checked before the core registered the wait.
    kept = &g_replies.Requests[waitIndex];
    gracht_server_defer_message(message, kept->Message);
    kept->State = __KeptHeld;
    g_replies.HeldCount++;
    return OS_EOK;
}

/**
 * @brief Send the late reply of a finished wait.
 * A failed send is logged and not repeated. The client can wait again.
 */
static void
__SendReply(
    _In_ struct gracht_message*           message,
    _In_ const struct GraphicsWaitAnswer* answer)
{
    int status;

    if (answer->Target == GraphicsWaitOnCompletion) {
        status = ctt_graphics_wait_completion_response(message, answer->Status, answer->Result);
    } else if (answer->Target == GraphicsWaitOnJobs) {
        status = ctt_graphics_wait_jobs_response(message, answer->Status);
    } else {
        status = ctt_graphics_wait_buffer_response(message, answer->Status);
    }
    if (status != 0) {
        WARNING("graphics: late reply to a wait failed to send (%i)", status);
    }
}

/**
 * @brief Free the place of a kept request.
 * The bytes are cleared, so the copied credentials of the client do not stay
 * in memory.
 */
static void
__ReleaseKept(
    _InOut_ struct __KeptRequest* kept)
{
    memset(kept->Message, 0, __KEPT_REQUEST_BYTES);
    kept->State = __KeptFree;
    g_replies.HeldCount--;
}

/**
 * @brief Answer one kept request if its wait has finished.
 * Taking the answer frees the core's entry, and the place is freed right
 * after. Both happen here and only here, so each kept request is answered at
 * most once and freed exactly once, also when no reply may be sent.
 * The reply is sent last, from a copy of the request. A send does not switch
 * jobs, but nothing here depends on that. Another job could keep a new request
 * at this index, answer the other waits or free every place at detach.
 */
static void
__AnswerKept(
    _In_ uint32_t waitIndex)
{
    _Alignas(struct gracht_message) uint8_t storage[__KEPT_REQUEST_BYTES];
    struct gracht_message*    request = (struct gracht_message*)&storage[0];
    struct __KeptRequest*     kept = &g_replies.Requests[waitIndex];
    struct GraphicsWaitAnswer answer;
    oserr_t                   status;

    if (kept->State != __KeptHeld) {
        return;
    }
    status = GraphicsWaitTake(g_replies.Service, waitIndex, &answer);
    if (status == OS_EINPROGRESS) {
        return;
    }
    if (status != OS_EOK) {
        // The core has no wait for this request, so nothing would ever answer
        // it. Free the place rather than keep it forever.
        ERROR("graphics: kept wait request %u has no wait in the core (%i)", waitIndex, (int)status);
        __ReleaseKept(kept);
        return;
    }
    if (answer.Reply != GraphicsWaitReplySend) {
        __ReleaseKept(kept);
        return;
    }

    // Nothing of g_replies may be used after the send, so the place is free
    // before it.
    gracht_server_defer_message(kept->Message, request);
    __ReleaseKept(kept);
    __SendReply(request, &answer);
}

void
GraphicsWaitRepliesAnswer(void)
{
    uint32_t i;

    // If a detach ever ran during one of the sends, it would set the capacity to
    // zero. So the capacity is read again for each index.
    for (i = 0; i < g_replies.Capacity; i++) {
        __AnswerKept(i);
    }
}

uint32_t
GraphicsWaitRepliesHeld(void)
{
    return g_replies.HeldCount;
}
