/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "protocol_private.h"
#include <ddk/graphics/wait.h>
#include <os/syslog.h>

/**
 * @brief Authenticate a wait request and check that it can be kept.
 * The size is checked before the core registers anything. A registered wait
 * must be kept, so the check cannot come later.
 * @return OS_EOK, an authentication error, or OS_EPROTOCOL for a request
 *         larger than any wait request.
 */
static oserr_t
__BeginWait(
    _In_    const struct gracht_message* message,
    _Out_   struct GraphicsRequest*      requestOut)
{
    oserr_t status;

    status = GraphicsRequestBegin(message, requestOut);
    if (status != OS_EOK) {
        return status;
    }
    if (!GraphicsWaitRequestFits(message)) {
        return OS_EPROTOCOL;
    }
    return OS_EOK;
}

/**
 * @brief Keep the request of a wait that the core has just registered.
 * When the request cannot be kept, the registration is undone, so the core's
 * entry is not lost, and the keep error is the reply.
 * @param status The core's answer to the wait.
 * @return OS_EINPROGRESS when the request is kept and the reply comes later.
 *         Otherwise the status to reply with now.
 */
static oserr_t
__KeepRegistered(
    _In_    struct GraphicsService* service,
    _In_    struct gracht_message*  message,
    _In_    oserr_t                 status,
    _In_    uint32_t                waitIndex)
{
    oserr_t keepStatus;
    oserr_t dropStatus;

    if (status != OS_EINPROGRESS) {
        return status;
    }
    keepStatus = GraphicsWaitRepliesKeep(message, waitIndex);
    if (keepStatus == OS_EOK) {
        return OS_EINPROGRESS;
    }
    dropStatus = GraphicsWaitDrop(service, waitIndex);
    if (dropStatus != OS_EOK) {
        ERROR("graphics: could not undo wait %u (%i)", waitIndex, (int)dropStatus);
    }
    return keepStatus;
}

void
ctt_graphics_wait_completion_invocation(
    _In_    struct gracht_message*               message,
    _In_    const struct ctt_graphicssessionref* sessionRef,
    _In_    const struct ctt_graphicsobjectref*  completionRef,
    _In_    uint64_t                             deadline)
{
    struct GraphicsRequest    request;
    struct GraphicsSessionRef session = __GraphicsSessionFromWire(sessionRef);
    struct GraphicsObjectRef  completion = __GraphicsObjectFromWire(completionRef);
    uint32_t                  waitIndex = 0;
    oserr_t                   result = OS_EOK;
    oserr_t                   status;

    status = __BeginWait(message, &request);
    if (status == OS_EOK) {
        status = GraphicsCompletionWait(
            request.Service,
            &request.Caller,
            &session,
            &completion,
            deadline,
            &waitIndex,
            &result
        );
        status = __KeepRegistered(request.Service, message, status, waitIndex);
    }

    // A kept request is answered later by GraphicsWaitRepliesAnswer, once the
    // core has finished the wait.
    if (status == OS_EINPROGRESS) {
        return;
    }
    ctt_graphics_wait_completion_response(message, status, result);
}

void
ctt_graphics_wait_buffer_invocation(
    _In_    struct gracht_message*               message,
    _In_    const struct ctt_graphicssessionref* sessionRef,
    _In_    const struct ctt_graphicsobjectref*  bufferRef,
    _In_    uint64_t                             deadline)
{
    struct GraphicsRequest    request;
    struct GraphicsSessionRef session = __GraphicsSessionFromWire(sessionRef);
    struct GraphicsObjectRef  buffer = __GraphicsObjectFromWire(bufferRef);
    uint32_t                  waitIndex = 0;
    oserr_t                   status;

    status = __BeginWait(message, &request);
    if (status == OS_EOK) {
        status = GraphicsBufferWait(
            request.Service,
            &request.Caller,
            &session,
            &buffer,
            deadline,
            &waitIndex
        );
        status = __KeepRegistered(request.Service, message, status, waitIndex);
    }
    if (status == OS_EINPROGRESS) {
        return;
    }
    ctt_graphics_wait_buffer_response(message, status);
}

void
ctt_graphics_wait_jobs_invocation(
    _In_    struct gracht_message*               message,
    _In_    const struct ctt_graphicssessionref* sessionRef,
    _In_    uint64_t                             requestId,
    _In_    uint64_t                             deadline)
{
    struct GraphicsRequest    request;
    struct GraphicsSessionRef session = __GraphicsSessionFromWire(sessionRef);
    uint32_t                  waitIndex = 0;
    oserr_t                   status;

    status = __BeginWait(message, &request);
    if (status == OS_EOK) {
        status = GraphicsJobsWait(
            request.Service,
            &request.Caller,
            &session,
            requestId,
            deadline,
            &waitIndex
        );
        status = __KeepRegistered(request.Service, message, status, waitIndex);
    }
    if (status == OS_EINPROGRESS) {
        return;
    }
    ctt_graphics_wait_jobs_response(message, status);
}
