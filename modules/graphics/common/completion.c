/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "private.h"

oserr_t
GraphicsFindCompletion(
    _In_    struct GraphicsService*         service,
    _In_    struct GraphicsSessionSlot*     session,
    _In_    const struct GraphicsObjectRef* reference,
    _Out_   struct GraphicsJobSlot**        jobOut)
{
    struct GraphicsJobSlot* job;

    if (reference->Type != GraphicsObjectCompletion || !reference->Slot ||
        reference->Slot > service->Info.Resources.MaxJobs) {
        return OS_ENOENT;
    }
    job = &session->Resources.Jobs[reference->Slot - 1];
    if (!job->Public || reference->Generation != job->Generation) {
        return OS_ENOENT;
    }
    *jobOut = job;
    return OS_EOK;
}

oserr_t
GraphicsCompletionResult(
    _In_    struct GraphicsService* service,
    _In_    struct GraphicsJobSlot* job,
    _Out_   oserr_t*                resultOut)
{
    // Never expose an intermediate signal if common cleanup still needs retry.
    if (job->State != GraphicsJobComplete) {
        return OS_EINPROGRESS;
    }
    return OSFencePoolPoll(&service->Resources.Pool, &job->Completion, resultOut);
}

oserr_t
GraphicsCompletionPoll(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* sessionRef,
    _In_    const struct GraphicsObjectRef*  completion,
    _Out_   oserr_t*                         resultOut)
{
    struct GraphicsSessionSlot* session;
    struct GraphicsJobSlot* job;
    oserr_t status;

    status = GraphicsFindSession(service, caller, sessionRef, &session);
    if (status != OS_EOK) {
        return status;
    }
    status = GraphicsFindCompletion(service, session, completion, &job);
    if (status != OS_EOK) {
        return status;
    }
    return GraphicsCompletionResult(service, job, resultOut);
}

oserr_t
GraphicsCompletionRelease(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* sessionRef,
    _In_    const struct GraphicsObjectRef*  completion)
{
    struct GraphicsSessionSlot* session;
    struct GraphicsJobSlot* job;
    oserr_t status;

    status = GraphicsFindSession(service, caller, sessionRef, &session);
    if (status != OS_EOK) {
        return status;
    }
    status = GraphicsFindCompletion(service, session, completion, &job);
    if (status != OS_EOK) {
        return status;
    }
    job->Public = false;
    // Pending waits on this completion end now with OS_ENOENT. The job goes on.
    GraphicsCheckWaits(service, session);
    (void)GraphicsCollectResources(service, session);
    return OS_EOK;
}
