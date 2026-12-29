/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_WAIT_H__
#define __GRAPHICS_WAIT_H__

#include <ddk/graphics/service.h>

/**
 * Waits let a client ask "tell me when this has ended" without polling. The
 * service executor must never block, so a wait is a table entry, and no thread
 * sleeps on it. The core decides when each wait ends and with what answer. The
 * protocol layer keeps the request message and sends the reply later.
 *
 * Time:
 * Every time value here is an absolute time on the monotonic clock, in
 * nanoseconds. That clock counts from boot and is the same for every process.
 * On Vali it is OSGetTime with OSTimeSource_MONOTONIC, as seconds times
 * 1000000000 plus nanoseconds. The core never reads a clock itself. The module
 * passes the current time to GraphicsServiceProgress, and the core checks
 * deadlines only then.
 *
 * Deadlines:
 * - GRAPHICS_WAIT_NO_DEADLINE (the largest 64-bit value) means no deadline.
 * - A deadline at or before the time of the last progress call has passed.
 *   Zero has always passed, so a wait with deadline zero is answered at once,
 *   like a poll. A client library maps a relative timeout of zero to zero.
 * - Any other deadline is checked on each progress call. A wait is therefore
 *   answered late by up to the time between two progress calls, never early.
 *
 * A wait is a question. It has no request ID, and it changes nothing in the
 * job, its buffers or its completion. A timeout leaves everything as it was.
 * A client that loses a reply asks again.
 */
#define GRAPHICS_WAIT_NO_DEADLINE UINT64_MAX

/** What a wait waits for. */
enum GraphicsWaitTarget {
    // One completion: the job it names has ended.
    GraphicsWaitOnCompletion = 1,
    // One buffer: every accepted job that uses it has ended.
    GraphicsWaitOnBuffer,
    // The jobs of a session up to a request ID: each of them has ended.
    GraphicsWaitOnJobs
};

/** Whether the protocol layer sends the answer of a finished wait. */
enum GraphicsWaitReply {
    GraphicsWaitReplySend = 1,
    // The client disconnected. No reply can reach it, so none is sent.
    GraphicsWaitReplyNone
};

/**
 * The answer to one finished wait.
 * Target: What the wait was on. The protocol layer picks the reply message by it.
 * Reply: Whether a reply is sent at all.
 * Status: OS_EOK when the target ended. OS_ETIMEOUT when the deadline passed
 *         first. OS_ENOENT when the reference was released or the session was
 *         closed. A wait on jobs has no reference, so only the close ends it. OS_ECANCELLED when the service stopped answering waits. A
 *         new wait in a stopping service gets OS_ECANCELLED at once too.
 *         OS_ENOTCONNECTED when the client disconnected (Reply is None then).
 * Result: For a completion with Status OS_EOK, the result of the job. That can
 *         be a failure, because a failed job has also ended. OS_EOK otherwise.
 */
struct GraphicsWaitAnswer {
    enum GraphicsWaitTarget Target;
    enum GraphicsWaitReply  Reply;
    oserr_t                 Status;
    oserr_t                 Result;
};

/**
 * @brief Number of wait table entries in the whole service.
 * Each session has MaxJobs entries of its own. Wait indexes run from zero to
 * this number minus one. The protocol layer sizes its storage for kept
 * requests from it.
 * @param service Live service.
 * @return The number of entries, or zero for a service without buffers.
 */
uint32_t
GraphicsWaitCapacity(
    _In_    const struct GraphicsService* service);

/**
 * @brief Wait until a job has ended, or answer at once when the answer is known.
 * The rules apply in this order: a stopping service gives OS_ECANCELLED before
 * the caller and the reference are looked at, a reference that does not
 * resolve gives OS_ENOENT, an ended job gives OS_EOK with its result, and a
 * deadline that has passed gives OS_ETIMEOUT. Only when none applies is the
 * wait registered.
 * @param service Serialized core.
 * @param caller Authenticated caller.
 * @param session Session containing the completion.
 * @param completion Public completion reference.
 * @param deadline Absolute monotonic time in nanoseconds, zero to poll, or
 *                 GRAPHICS_WAIT_NO_DEADLINE.
 * @param waitIndexOut Receives the wait index on OS_EINPROGRESS only.
 * @param resultOut Receives the job result on OS_EOK only.
 * @return OS_EOK, OS_ETIMEOUT, OS_EINPROGRESS when the wait was registered and
 *         will be answered later, OS_EBUSY when the session's wait table is
 *         full (nothing is registered), OS_ECANCELLED when the service is
 *         stopping (nothing is registered), or a lookup or authentication error.
 */
oserr_t
GraphicsCompletionWait(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* session,
    _In_    const struct GraphicsObjectRef*  completion,
    _In_    uint64_t                         deadline,
    _Out_   uint32_t*                        waitIndexOut,
    _Out_   oserr_t*                         resultOut);

/**
 * @brief Wait until no accepted job uses a buffer, or answer at once.
 * This is the question a client asks before it reads back or reuses a buffer.
 * It counts every accepted job that uses the buffer, also through a mapping,
 * also from another context, and also a job accepted while the wait is
 * pending. It is the same count query_buffer reports as PendingUses. The rules
 * apply in the order of GraphicsCompletionWait.
 * @param service Serialized core.
 * @param caller Authenticated caller.
 * @param session Session containing the buffer.
 * @param buffer Public buffer reference.
 * @param deadline Absolute monotonic time in nanoseconds, zero to poll, or
 *                 GRAPHICS_WAIT_NO_DEADLINE.
 * @param waitIndexOut Receives the wait index on OS_EINPROGRESS only.
 * @return OS_EOK when no job uses the buffer, OS_ETIMEOUT, OS_EINPROGRESS when
 *         the wait was registered, OS_EBUSY when the session's wait table is
 *         full, OS_ECANCELLED when the service is stopping, or a lookup or
 *         authentication error.
 */
oserr_t
GraphicsBufferWait(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* session,
    _In_    const struct GraphicsObjectRef*  buffer,
    _In_    uint64_t                         deadline,
    _Out_   uint32_t*                        waitIndexOut);

/**
 * @brief Wait until every job of the session that was accepted with a request
 *        ID at or below requestId has ended, or answer at once.
 * A client that keeps, for each buffer, the request ID of the last job that
 * used it asks this to learn whether that job has ended, without holding its
 * completion. A failed job has ended too, and no result is reported. Jobs
 * with a higher request ID do not count, also while they are pending. A
 * released completion changes nothing. The rules apply in this order: a
 * stopping service gives OS_ECANCELLED before the caller is looked at, a
 * request ID of zero or above that of the newest accepted job gives
 * OS_EINVALPARAMS, a closing session gives OS_ENOENT, no such job pending
 * gives OS_EOK, and a deadline that has passed gives OS_ETIMEOUT. Only when none applies is the wait registered.
 * A request ID that no job has yet is refused, because a job accepted later
 * with that ID would not be covered by an answer given before it.
 * @param service Serialized core.
 * @param caller Authenticated caller.
 * @param session Session of the jobs.
 * @param requestId Highest request ID the wait covers. Nonzero.
 * @param deadline Absolute monotonic time in nanoseconds, zero to poll, or
 *                 GRAPHICS_WAIT_NO_DEADLINE.
 * @param waitIndexOut Receives the wait index on OS_EINPROGRESS only.
 * @return OS_EOK when none of those jobs is pending, OS_ETIMEOUT,
 *         OS_EINPROGRESS when the wait was registered, OS_EBUSY when the
 *         session's wait table is full, OS_ECANCELLED when the service is
 *         stopping, OS_EINVALPARAMS for a request ID outside the rules above,
 *         OS_ENOENT for a closing session, or an authentication error.
 */
oserr_t
GraphicsJobsWait(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* session,
    _In_    uint64_t                         requestId,
    _In_    uint64_t                         deadline,
    _Out_   uint32_t*                        waitIndexOut);

/**
 * @brief Hand over the answer of a finished wait and free its table entry.
 * Each finished wait is handed over exactly once. The protocol layer calls this
 * for every request it keeps, after each call that can end waits.
 * @param service Serialized core.
 * @param waitIndex Index from a registration that returned OS_EINPROGRESS.
 * @param answerOut Receives the answer on OS_EOK only.
 * @return OS_EOK with the entry freed, OS_EINPROGRESS while the wait goes on,
 *         or OS_ENOENT when no wait uses this index.
 */
oserr_t
GraphicsWaitTake(
    _InOut_ struct GraphicsService*    service,
    _In_    uint32_t                   waitIndex,
    _Out_   struct GraphicsWaitAnswer* answerOut);

/**
 * @brief Undo a registration whose request the protocol layer could not keep.
 * The entry is freed and no answer is given. Without this the wait would
 * finish later with nobody to take it, and its entry would be lost for the
 * life of the service.
 * @param service Serialized core.
 * @param waitIndex Index from a registration that returned OS_EINPROGRESS.
 * @return OS_EOK, or OS_ENOENT when no pending wait uses this index.
 */
oserr_t
GraphicsWaitDrop(
    _InOut_ struct GraphicsService* service,
    _In_    uint32_t                waitIndex);

/**
 * @brief End every pending wait of the service with OS_ECANCELLED.
 * The protocol layer calls this when it detaches, and GraphicsServiceDestroy
 * calls it too. The jobs go on. The ended waits stay in the table until
 * GraphicsWaitTake hands them over, or until the service is freed.
 * @param service Serialized core.
 */
void
GraphicsServiceEndWaits(
    _InOut_ struct GraphicsService* service);

#endif
