/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "private.h"

/**
 * @brief Tell whether an earlier job of the session must end before this job
 *        may start. An earlier job blocks when it has not ended and:
 * - it runs in the same context, because jobs of a context run in request
 *   order, or
 * - either job is a session job. A session job counts as using every mapped
 *   buffer, so it runs after everything accepted before it, and everything
 *   accepted after it runs after it. This also makes session jobs end in the
 *   order they were accepted, which SessionJobsEnded relies on.
 * Request IDs grow with each accepted job of a session, so they give the
 * order of acceptance. Slots can be reused out of order, so table positions
 * do not.
 * @return True while such an earlier job has not ended.
 */
static bool
__EarlierJobBlocks(
    _In_    struct GraphicsService*     service,
    _In_    struct GraphicsSessionSlot* session,
    _In_    struct GraphicsJobSlot*     job)
{
    struct GraphicsJobSlot* previous;
    uint32_t i;

    for (i = 0; i < service->Info.Resources.MaxJobs; i++) {
        previous = &session->Resources.Jobs[i];
        if (previous->State == GraphicsJobFree || previous->State == GraphicsJobComplete) {
            continue;
        }
        if (previous->RequestId >= job->RequestId) {
            continue;
        }
        if (previous->Context == job->Context || previous->Form == GraphicsJobFormSession ||
            job->Form == GraphicsJobFormSession) {
            return true;
        }
    }
    return false;
}

/**
 * @brief Poll the explicit dependencies that admission found still pending.
 * Each one that has ended is released at once, and its failure is recorded in
 * DependencyResult.
 * @return OS_EOK when all have ended, OS_EINPROGRESS while one is pending, or
 *         a pool error with the failing reference kept.
 */
static oserr_t
__PollExplicitDependencies(
    _In_    struct GraphicsService* service,
    _InOut_ struct GraphicsJobSlot* job)
{
    OSFenceReference_t* fence;
    oserr_t             result;
    oserr_t             status;
    bool                pending = false;
    uint32_t            i;

    for (i = 0; i < job->DependencyCount; i++) {
        fence = &job->Arrays.DependencyFences[i];
        if (fence->Generation == 0) {
            continue;
        }
        status = OSFencePoolPoll(&service->Resources.Pool, fence, &result);
        if (status == OS_EINPROGRESS) {
            pending = true;
            continue;
        }
        if (status != OS_EOK) {
            return status;
        }
        if (job->DependencyResult == OS_EOK) {
            job->DependencyResult = result;
        }
        status = OSFencePoolRelease(&service->Resources.Pool, fence);
        if (status != OS_EOK) {
            return status;
        }
        // The release cleared the reference, so it is skipped from now on.
    }
    return pending ? OS_EINPROGRESS : OS_EOK;
}

/**
 * @brief Poll everything a waiting job depends on: the earlier users of its
 *        buffers and its explicit dependencies. Both kinds are always polled,
 *        so every ended reference is released even while another is pending.
 * @param resultOut On OS_EOK, the first failure that must fail the job, or
 *                  OS_EOK. A failed buffer writer comes before a failed
 *                  explicit dependency.
 * @return OS_EOK when everything ended, OS_EINPROGRESS, or a poll error.
 */
static oserr_t
__PollDependencies(
    _In_    struct GraphicsService* service,
    _InOut_ struct GraphicsJobSlot* job,
    _Out_   oserr_t*                resultOut)
{
    oserr_t bufferResult = OS_EOK;
    oserr_t bufferStatus;
    oserr_t explicitStatus;

    bufferStatus = OSBufferAccessPoll(&job->Access, &bufferResult);
    explicitStatus = __PollExplicitDependencies(service, job);
    if (bufferStatus != OS_EOK && bufferStatus != OS_EINPROGRESS) {
        return bufferStatus;
    }
    if (explicitStatus != OS_EOK && explicitStatus != OS_EINPROGRESS) {
        return explicitStatus;
    }
    if (bufferStatus == OS_EINPROGRESS || explicitStatus == OS_EINPROGRESS) {
        return OS_EINPROGRESS;
    }
    *resultOut = bufferResult != OS_EOK ? bufferResult : job->DependencyResult;
    return OS_EOK;
}

/**
 * @brief Start a waiting job once the earlier jobs that block it (see
 *        __EarlierJobBlocks) and everything it depends on have ended.
 * A failed dependency or a rejected Start guarantees that no access began. The
 * job then moves to Finishing with that error and never calls Start.
 * @return OS_EOK, also while the job keeps waiting, or a poll error.
 */
static oserr_t
__TryStart(
    _InOut_ struct GraphicsService*     service,
    _InOut_ struct GraphicsSessionSlot* session,
    _InOut_ struct GraphicsJobSlot*     job)
{
    oserr_t result = OS_EOK;
    oserr_t status;

    if (__EarlierJobBlocks(service, session, job)) {
        return OS_EOK;
    }
    status = __PollDependencies(service, job, &result);
    if (status == OS_EINPROGRESS) {
        return OS_EOK;
    }
    if (status != OS_EOK) {
        return status;
    }
    if (result == OS_EOK) {
        result = service->Backend.Jobs->Start(service->Backend.Device, job->BackendJob);
        if (result == OS_EOK) {
            job->State = GraphicsJobRunning;
            return OS_EOK;
        }
    }
    job->Result = result;
    job->State = GraphicsJobFinishing;
    return OS_EOK;
}

/**
 * @brief Ask the backend whether a running job has stopped.
 * @return OS_EOK, also while it runs, or the poll error. A poll error is no
 *         proof that the job stopped, so the job stays Running and keeps every
 *         context, storage and mapping it uses.
 */
static oserr_t
__PollRunning(
    _InOut_ struct GraphicsService* service,
    _InOut_ struct GraphicsJobSlot* job)
{
    oserr_t status;

    status = service->Backend.Jobs->Poll(service->Backend.Device, job->BackendJob, &job->Result);
    if (status == OS_EINPROGRESS) {
        return OS_EOK;
    }
    if (status != OS_EOK) {
        return status;
    }
    job->State = GraphicsJobFinishing;
    return OS_EOK;
}

/**
 * @brief Publish the result of a stopped job and drop its uses.
 * Order matters for two reasons. libos signals the completion before the
 * counts drop, so nothing can free or unbind storage while a later job could
 * still see this job as active. And when Finish fails, the job stays Finishing
 * with all its counts, so the retry drops them exactly once.
 * @return OS_EOK, or the libos error with the job kept in Finishing for retry.
 */
static oserr_t
__FinishJob(
    _InOut_ struct GraphicsService*     service,
    _InOut_ struct GraphicsSessionSlot* session,
    _InOut_ struct GraphicsJobSlot*     job)
{
    oserr_t status;

    status = OSBufferAccessFinish(&job->Access, job->Result);
    if (status != OS_EOK) {
        return status;
    }
    service->Backend.Jobs->Destroy(service->Backend.Device, job->BackendJob);
    job->BackendJob = NULL;
    GraphicsJobDropUses(session, job);
    job->State = GraphicsJobComplete;
    return OS_EOK;
}

static oserr_t
__AdvanceJob(
    _InOut_ struct GraphicsService*     service,
    _InOut_ struct GraphicsSessionSlot* session,
    _InOut_ struct GraphicsJobSlot*     job)
{
    oserr_t status = OS_EOK;

    if (job->State == GraphicsJobWaiting) {
        status = __TryStart(service, session, job);
    } else if (job->State == GraphicsJobRunning) {
        status = __PollRunning(service, job);
    }
    if (status != OS_EOK || job->State != GraphicsJobFinishing) {
        return status;
    }
    return __FinishJob(service, session, job);
}

oserr_t
GraphicsJobStartAccepted(
    _InOut_ struct GraphicsService*     service,
    _InOut_ struct GraphicsSessionSlot* session,
    _InOut_ struct GraphicsJobSlot*     job)
{
    // Only the start is tried here. A job that the start moved to Finishing
    // is finished by the next progress call, because fences end only during
    // progress (see __ReleaseEndedDependencies).
    if (job->State != GraphicsJobWaiting) {
        return OS_EOK;
    }
    return __TryStart(service, session, job);
}

/**
 * @brief Release every reference that waiting jobs hold to fences that ended.
 * Fences end only during progress. Running this after all jobs advanced, and
 * before collection frees any job entry, means no waiting job keeps an ended
 * fence alive. The fence pool size in resources.c depends on this.
 * @return OS_EOK, or the first poll error.
 */
static oserr_t
__ReleaseEndedDependencies(
    _InOut_ struct GraphicsService*     service,
    _InOut_ struct GraphicsSessionSlot* session)
{
    struct GraphicsJobSlot* job;
    oserr_t                 firstError = OS_EOK;
    oserr_t                 result;
    oserr_t                 status;
    uint32_t                i;

    for (i = 0; i < service->Info.Resources.MaxJobs; i++) {
        job = &session->Resources.Jobs[i];
        if (job->State != GraphicsJobWaiting) {
            continue;
        }
        status = __PollDependencies(service, job, &result);
        if (firstError == OS_EOK && status != OS_EOK && status != OS_EINPROGRESS) {
            firstError = status;
        }
    }
    return firstError;
}

oserr_t
GraphicsServiceProgress(
    _InOut_ struct GraphicsService* service,
    _In_    uint64_t                now)
{
    struct GraphicsSessionSlot* session;
    oserr_t firstError = OS_EOK;
    oserr_t status;
    uint32_t i;
    uint32_t j;

    // Time never moves back for the core. A deadline that has passed once
    // stays passed, also if a module passes an older time by mistake.
    if (now > service->LastProgressTime) {
        service->LastProgressTime = now;
    }

    // Four passes, in this order: advance every job, release ended
    // dependencies, collect, then check waits. Collection may free job
    // entries, and by then no waiting job may still hold a reference to their
    // fences. Waits come last, so each wait sees every job that ended in this
    // call. Waits hold no fence references, so they do not change the pool
    // size reasoning.
    for (i = 0; i < service->Info.MaxSessions; i++) {
        session = &service->Sessions[i];
        for (j = 0; j < service->Info.Resources.MaxJobs; j++) {
            status = __AdvanceJob(service, session, &session->Resources.Jobs[j]);
            if (firstError == OS_EOK && status != OS_EOK) {
                firstError = status;
            }
        }
    }
    for (i = 0; i < service->Info.MaxSessions; i++) {
        status = __ReleaseEndedDependencies(service, &service->Sessions[i]);
        if (firstError == OS_EOK && status != OS_EOK) {
            firstError = status;
        }
    }

    // Cleanup remains independent of the requesting client. A failed job in
    // one session does not prevent other sessions from advancing or draining.
    status = GraphicsServiceCollect(service);
    if (firstError == OS_EOK && status != OS_EOK) {
        firstError = status;
    }

    // Waits are checked also after an error above. A job that ended still
    // has a valid answer, and a passed deadline has still passed. The
    // progress record of each session gets the same answer as its waits,
    // because both read the job table as this pass left it.
    for (i = 0; i < service->Info.MaxSessions; i++) {
        GraphicsProgressRecordUpdate(service, &service->Sessions[i]);
        GraphicsCheckWaits(service, &service->Sessions[i]);
    }
    return firstError;
}
