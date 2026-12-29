/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * Waits on completions, buffers and jobs. A wait entry moves Free -> Pending ->
 * Finished -> Free. Registration makes it Pending. One of the rules below, or
 * an early end, makes it Finished with its answer. GraphicsWaitTake hands the
 * answer over and makes it Free again. Nothing here allocates or blocks.
 */
#include "private.h"
#include <string.h>

uint32_t
GraphicsWaitCapacity(
    _In_    const struct GraphicsService* service)
{
    return service->Info.MaxSessions * __GraphicsWaitCapacity(service);
}

/**
 * @brief Tell whether a deadline has passed at the given time.
 * GRAPHICS_WAIT_NO_DEADLINE never passes, also not at the largest time.
 */
static bool
__DeadlinePassed(
    _In_    uint64_t deadline,
    _In_    uint64_t now)
{
    if (deadline == GRAPHICS_WAIT_NO_DEADLINE) {
        return false;
    }
    return deadline <= now;
}

/**
 * @brief Tell whether the reference the wait was registered on still resolves.
 * A released reference is no longer public. Every path that releases a
 * reference checks the session's waits at once, so a pending wait always sees
 * Public go false before its entry can be freed and used again. The generation
 * comparison is a second line of defence for that rule. Normal use never
 * reaches it. A wait on jobs names no reference. Closing the session ends it,
 * the same way closing ends the other waits by dropping every reference.
 */
static bool
__TargetResolves(
    _In_    const struct GraphicsSessionSlot* session,
    _In_    const struct GraphicsWaitSlot*    wait)
{
    if (wait->Target == GraphicsWaitOnCompletion) {
        return wait->Job->Public && wait->Job->Generation == wait->Generation;
    }
    if (wait->Target == GraphicsWaitOnJobs) {
        return session->State == GraphicsSlotActive;
    }
    return wait->Buffer->Public && wait->Buffer->Generation == wait->Generation;
}

/**
 * @brief Tell whether a job table entry holds a job that has not ended.
 * A job has ended once it is Complete, whatever its result, and a Free entry
 * holds no job. A job in Finishing has stopped on the hardware, but its
 * completion is not published yet, so it is still pending.
 */
static bool
__JobPending(
    _In_    const struct GraphicsJobSlot* job)
{
    return job->State != GraphicsJobFree && job->State != GraphicsJobComplete;
}

/**
 * @brief Tell whether a job accepted with a request ID at or below requestId
 *        has not ended yet. One scan of the session's job table.
 * Request IDs grow with each accepted job, so they also tell which jobs were
 * accepted before a given one.
 */
static bool
__JobsPending(
    _In_    const struct GraphicsService*     service,
    _In_    const struct GraphicsSessionSlot* session,
    _In_    uint64_t                          requestId)
{
    const struct GraphicsJobSlot* job;
    uint32_t                      i;

    for (i = 0; i < service->Info.Resources.MaxJobs; i++) {
        job = &session->Resources.Jobs[i];
        if (!__JobPending(job)) {
            continue;
        }
        if (job->RequestId <= requestId) {
            return true;
        }
    }
    return false;
}

uint64_t
GraphicsJobsEndedThrough(
    _In_    const struct GraphicsService*     service,
    _In_    const struct GraphicsSessionSlot* session)
{
    const struct GraphicsJobSlot* job;
    uint64_t                      lowest = 0;
    uint32_t                      i;

    // The same scan as __JobsPending, but for the lowest pending request ID.
    // Request IDs are never zero, so zero means that no job is pending.
    for (i = 0; i < service->Info.Resources.MaxJobs; i++) {
        job = &session->Resources.Jobs[i];
        if (!__JobPending(job)) {
            continue;
        }
        if (lowest == 0 || job->RequestId < lowest) {
            lowest = job->RequestId;
        }
    }
    if (lowest == 0) {
        return session->Resources.LastSubmissionId;
    }
    return lowest - 1;
}

/**
 * @brief Read whether the target of a wait has ended.
 * @param resultOut Receives the job result when a completion has ended.
 * @return OS_EINPROGRESS while it goes on. For a completion, then the answer of
 *         the fence pool. For a buffer, OS_EOK once no accepted job uses it:
 *         no list job that names it and no session job accepted while it had
 *         a live mapping. For jobs, OS_EOK once none of them is pending.
 */
static oserr_t
__TargetState(
    _In_    struct GraphicsService*           service,
    _In_    const struct GraphicsSessionSlot* session,
    _In_    const struct GraphicsWaitSlot*    wait,
    _Out_   oserr_t*                          resultOut)
{
    if (wait->Target == GraphicsWaitOnCompletion) {
        return GraphicsCompletionResult(service, wait->Job, resultOut);
    }
    if (wait->Target == GraphicsWaitOnJobs) {
        return __JobsPending(service, session, wait->RequestId) ? OS_EINPROGRESS : OS_EOK;
    }
    if (wait->Buffer->PendingJobs != 0 || GraphicsBufferSessionUses(session, wait->Buffer) != 0) {
        return OS_EINPROGRESS;
    }
    return OS_EOK;
}

/**
 * @brief Decide the answer to a wait in a service that answers waits. A
 *        stopping service answers OS_ECANCELLED before it gets here (see
 *        __AnswerIfStopping). The rules apply in this order:
 * 1. A reference that does not resolve gives OS_ENOENT. That is the answer a
 *    new wait on the same reference would get.
 * 2. An ended target gives its answer, also when the deadline passed in the
 *    same progress call. The client then gets the result.
 * 3. A passed deadline gives OS_ETIMEOUT. Nothing else changes: the job, its
 *    buffers and its completion stay exactly as they were.
 * @param resultOut Receives the job result for an ended completion. Left as it
 *                  is otherwise.
 * @return OS_EINPROGRESS while no rule applies, otherwise the final status.
 */
static oserr_t
__Decide(
    _In_    struct GraphicsService*           service,
    _In_    const struct GraphicsSessionSlot* session,
    _In_    const struct GraphicsWaitSlot*    wait,
    _InOut_ oserr_t*                          resultOut)
{
    oserr_t status;

    if (!__TargetResolves(session, wait)) {
        return OS_ENOENT;
    }
    status = __TargetState(service, session, wait, resultOut);
    if (status != OS_EINPROGRESS) {
        return status;
    }
    if (__DeadlinePassed(wait->Deadline, service->LastProgressTime)) {
        return OS_ETIMEOUT;
    }
    return OS_EINPROGRESS;
}

/** Record the answer of a pending wait and mark it Finished. */
static void
__Finish(
    _InOut_ struct GraphicsWaitSlot* wait,
    _In_    oserr_t                  status,
    _In_    oserr_t                  result,
    _In_    enum GraphicsWaitReply   reply)
{
    wait->Answer.Target = wait->Target;
    wait->Answer.Reply = reply;
    wait->Answer.Status = status;
    wait->Answer.Result = result;
    wait->State = GraphicsWaitFinished;
}

/**
 * @brief Store a wait whose answer is not known yet in a free entry of the
 *        session's table.
 * @return OS_EINPROGRESS with the wait index, or OS_EBUSY when the table is
 *         full. A full table keeps nothing.
 */
static oserr_t
__Register(
    _InOut_ struct GraphicsService*        service,
    _InOut_ struct GraphicsSessionSlot*    session,
    _In_    const struct GraphicsWaitSlot* request,
    _Out_   uint32_t*                      waitIndexOut)
{
    struct GraphicsWaitSlot* wait;
    uint32_t                 i;

    for (i = 0; i < __GraphicsWaitCapacity(service); i++) {
        wait = &session->Resources.Waits[i];
        if (wait->State != GraphicsWaitFree) {
            continue;
        }
        *wait = *request;
        wait->State = GraphicsWaitPending;
        *waitIndexOut = (uint32_t)(wait - service->Resources.Waits);
        return OS_EINPROGRESS;
    }
    return OS_EBUSY;
}

/**
 * @brief Answer a wait at once when a rule applies, otherwise register it.
 * Both public wait calls end here, so a new wait and a pending wait are
 * decided by the same rules.
 * @param resultOut Receives the job result for an ended completion.
 * @return The answer, OS_EINPROGRESS when registered, or OS_EBUSY.
 */
static oserr_t
__AnswerOrRegister(
    _InOut_ struct GraphicsService*        service,
    _InOut_ struct GraphicsSessionSlot*    session,
    _In_    const struct GraphicsWaitSlot* request,
    _Out_   uint32_t*                      waitIndexOut,
    _InOut_ oserr_t*                       resultOut)
{
    oserr_t status;

    status = __Decide(service, session, request, resultOut);
    if (status != OS_EINPROGRESS) {
        return status;
    }
    return __Register(service, session, request, waitIndexOut);
}

/**
 * @brief Answer every new wait in a stopping service with OS_ECANCELLED.
 * This rule comes first, before the caller and the reference are looked at. A
 * stopping service answers no waits at all, and its sessions are closing, so
 * a lookup would only give a less useful answer. Registering the wait instead
 * would keep it pending until the next destroy attempt.
 * @return OS_ECANCELLED in a stopping service, otherwise OS_EOK.
 */
static oserr_t
__AnswerIfStopping(
    _In_    const struct GraphicsService* service)
{
    return service->Stopping ? OS_ECANCELLED : OS_EOK;
}

oserr_t
GraphicsCompletionWait(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* sessionRef,
    _In_    const struct GraphicsObjectRef*  completion,
    _In_    uint64_t                         deadline,
    _Out_   uint32_t*                        waitIndexOut,
    _Out_   oserr_t*                         resultOut)
{
    struct GraphicsSessionSlot* session;
    struct GraphicsJobSlot*     job;
    struct GraphicsWaitSlot     request = { 0 };
    oserr_t                     result = OS_EOK;
    oserr_t                     status;

    status = __AnswerIfStopping(service);
    if (status != OS_EOK) {
        return status;
    }
    status = GraphicsFindSession(service, caller, sessionRef, &session);
    if (status != OS_EOK) {
        return status;
    }
    status = GraphicsFindCompletion(service, session, completion, &job);
    if (status != OS_EOK) {
        return status;
    }
    request.Target = GraphicsWaitOnCompletion;
    request.Job = job;
    request.Generation = job->Generation;
    request.Deadline = deadline;
    status = __AnswerOrRegister(service, session, &request, waitIndexOut, &result);
    if (status == OS_EOK) {
        *resultOut = result;
    }
    return status;
}

oserr_t
GraphicsBufferWait(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* sessionRef,
    _In_    const struct GraphicsObjectRef*  bufferRef,
    _In_    uint64_t                         deadline,
    _Out_   uint32_t*                        waitIndexOut)
{
    struct GraphicsSessionSlot* session;
    struct GraphicsBufferSlot*  buffer;
    struct GraphicsWaitSlot     request = { 0 };
    oserr_t                     result = OS_EOK;
    oserr_t                     status;

    status = __AnswerIfStopping(service);
    if (status != OS_EOK) {
        return status;
    }
    status = GraphicsFindSession(service, caller, sessionRef, &session);
    if (status != OS_EOK) {
        return status;
    }
    status = GraphicsFindBuffer(service, session, bufferRef, &buffer);
    if (status != OS_EOK) {
        return status;
    }
    request.Target = GraphicsWaitOnBuffer;
    request.Buffer = buffer;
    request.Generation = buffer->Generation;
    request.Deadline = deadline;
    return __AnswerOrRegister(service, session, &request, waitIndexOut, &result);
}

oserr_t
GraphicsJobsWait(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* sessionRef,
    _In_    uint64_t                         requestId,
    _In_    uint64_t                         deadline,
    _Out_   uint32_t*                        waitIndexOut)
{
    struct GraphicsSessionSlot* session;
    struct GraphicsWaitSlot     request = { 0 };
    oserr_t                     result = OS_EOK;
    oserr_t                     status;

    status = __AnswerIfStopping(service);
    if (status != OS_EOK) {
        return status;
    }
    status = GraphicsFindSession(service, caller, sessionRef, &session);
    if (status != OS_EOK) {
        return status;
    }
    if (!requestId) {
        return OS_EINVALPARAMS;
    }

    // An ID that no job has yet could be taken by a job accepted after the
    // answer, which the answer would then not cover. A closing session is
    // answered OS_ENOENT by the rules every wait shares (__TargetResolves).
    if (requestId > session->Resources.LastSubmissionId) {
        return OS_EINVALPARAMS;
    }
    request.Target = GraphicsWaitOnJobs;
    request.RequestId = requestId;
    request.Deadline = deadline;
    return __AnswerOrRegister(service, session, &request, waitIndexOut, &result);
}

oserr_t
GraphicsWaitTake(
    _InOut_ struct GraphicsService*    service,
    _In_    uint32_t                   waitIndex,
    _Out_   struct GraphicsWaitAnswer* answerOut)
{
    struct GraphicsWaitSlot* wait;

    if (waitIndex >= GraphicsWaitCapacity(service)) {
        return OS_ENOENT;
    }
    wait = &service->Resources.Waits[waitIndex];
    if (wait->State == GraphicsWaitFree) {
        return OS_ENOENT;
    }
    if (wait->State == GraphicsWaitPending) {
        return OS_EINPROGRESS;
    }

    // Free the entry in the same step that hands the answer over, so a second
    // take of the same index finds nothing. Clear it whole, so no pointer to
    // a job or buffer survives into the next wait that uses this entry.
    *answerOut = wait->Answer;
    memset(wait, 0, sizeof(*wait));
    return OS_EOK;
}

oserr_t
GraphicsWaitDrop(
    _InOut_ struct GraphicsService* service,
    _In_    uint32_t                waitIndex)
{
    struct GraphicsWaitSlot* wait;

    if (waitIndex >= GraphicsWaitCapacity(service)) {
        return OS_ENOENT;
    }
    wait = &service->Resources.Waits[waitIndex];
    if (wait->State != GraphicsWaitPending) {
        return OS_ENOENT;
    }
    memset(wait, 0, sizeof(*wait));
    return OS_EOK;
}

void
GraphicsCheckWaits(
    _InOut_ struct GraphicsService*     service,
    _InOut_ struct GraphicsSessionSlot* session)
{
    struct GraphicsWaitSlot* wait;
    oserr_t                  result;
    oserr_t                  status;
    uint32_t                 i;

    for (i = 0; i < __GraphicsWaitCapacity(service); i++) {
        wait = &session->Resources.Waits[i];
        if (wait->State != GraphicsWaitPending) {
            continue;
        }
        result = OS_EOK;
        status = __Decide(service, session, wait, &result);
        if (status != OS_EINPROGRESS) {
            __Finish(wait, status, result, GraphicsWaitReplySend);
        }
    }
}

void
GraphicsEndWaitsWithoutReply(
    _InOut_ struct GraphicsService*     service,
    _InOut_ struct GraphicsSessionSlot* session)
{
    struct GraphicsWaitSlot* wait;
    uint32_t                 i;

    for (i = 0; i < __GraphicsWaitCapacity(service); i++) {
        wait = &session->Resources.Waits[i];
        if (wait->State == GraphicsWaitPending) {
            __Finish(wait, OS_ENOTCONNECTED, OS_EOK, GraphicsWaitReplyNone);
            continue;
        }
        // A wait that finished but was not handed over yet must not reach a
        // new client that gets the same endpoint.
        if (wait->State == GraphicsWaitFinished) {
            wait->Answer.Reply = GraphicsWaitReplyNone;
        }
    }
}

void
GraphicsServiceEndWaits(
    _InOut_ struct GraphicsService* service)
{
    struct GraphicsWaitSlot* wait;
    uint32_t                 i;

    for (i = 0; i < GraphicsWaitCapacity(service); i++) {
        wait = &service->Resources.Waits[i];
        if (wait->State == GraphicsWaitPending) {
            __Finish(wait, OS_ECANCELLED, OS_EOK, GraphicsWaitReplySend);
        }
    }
}
