/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "private.h"
#include <os/syslog.h>
#include <string.h>

/**
 * What one admission has taken so far. Every failure after the job entry was
 * chosen goes through __GiveBack, which returns exactly these and nothing else.
 * Job: The free job entry used for staging. It stays free until __RecordJob.
 * Index: Position of Job in the session's job table.
 * DependenciesResolved: Number of dependencies looked at. Those among them with
 *                       a nonzero fence in Job->Arrays.DependencyFences hold a
 *                       reference.
 * Producer: The taken completion. Publication moves it into the libos job and
 *           clears it. Job->Completion holds a second reference to the same fence.
 * Job->BackendJob: The prepared backend job, NULL until Prepare succeeds.
 */
struct __Admission {
    struct GraphicsJobSlot* Job;
    uint32_t                Index;
    uint32_t                DependenciesResolved;
    OSFenceReference_t      Producer;
};

static void
__CompletionReference(
    _In_    const struct GraphicsJobSlot* job,
    _In_    uint32_t                      index,
    _Out_   struct GraphicsObjectRef*     reference)
{
    reference->Slot = index + 1;
    reference->Generation = job->Generation;
    reference->Type = GraphicsObjectCompletion;
}

static bool
__ValidMode(
    _In_    enum GraphicsAccessMode mode)
{
    return mode >= GraphicsAccessRead && mode <= GraphicsAccessOverwrite;
}

/**
 * @brief Check one entry of a request against the rules of its form.
 * A list job entry may name a buffer or a mapping, with any known mode. A
 * session job entry names a mapping the command points the hardware at, and
 * a session job counts as a writer, so its mode is Write.
 */
static bool
__ValidEntry(
    _In_    enum GraphicsJobForm            form,
    _In_    const struct GraphicsJobAccess* access)
{
    if (form == GraphicsJobFormList) {
        return __ValidMode(access->Mode);
    }
    return access->Object.Type == GraphicsObjectMapping && access->Mode == GraphicsAccessWrite;
}

/**
 * @brief Check the shape of a request before anything is looked up.
 * @return OS_EOK, or OS_EINVALPARAMS for a zero ID, a missing Prepare, an
 *         unknown form, an empty or too long list, a missing array, an unknown
 *         mode or a session job entry that is not a mapping with mode Write.
 */
static oserr_t
__CheckRequest(
    _In_    const struct GraphicsService*    service,
    _In_    const struct GraphicsJobRequest* request,
    _In_    GraphicsPrepareJobFn             prepare)
{
    const struct GraphicsResourceLimits* limits = &service->Info.Resources;
    uint32_t                             i;

    if (!request->RequestId || prepare == NULL) {
        return OS_EINVALPARAMS;
    }
    if (request->Form != GraphicsJobFormList && request->Form != GraphicsJobFormSession) {
        return OS_EINVALPARAMS;
    }
    if (request->AccessCount == 0 || request->AccessCount > limits->MaxJobAccesses ||
        request->Accesses == NULL) {
        return OS_EINVALPARAMS;
    }
    if (request->DependencyCount > limits->MaxJobDependencies ||
        (request->DependencyCount != 0 && request->Dependencies == NULL)) {
        return OS_EINVALPARAMS;
    }
    for (i = 0; i < request->AccessCount; i++) {
        if (!__ValidEntry(request->Form, &request->Accesses[i])) {
            return OS_EINVALPARAMS;
        }
    }
    return OS_EOK;
}

/**
 * @brief Compare a recorded job with a retried request, field by field.
 * @return True only when the form, the context, every access and mode, every
 *         dependency, their order, the key and the Prepare callback are all
 *         the same.
 */
static bool
__SameRequest(
    _In_    const struct GraphicsJobSlot*    job,
    _In_    const struct GraphicsJobRequest* request,
    _In_    GraphicsPrepareJobFn             prepare)
{
    const struct GraphicsJobAccessRecord* accesses = job->Arrays.Accesses;
    uint32_t                              i;

    if (job->Form != request->Form) {
        return false;
    }
    if (job->Prepare != prepare || !GraphicsObjectRefEqual(&job->ContextRef, &request->Context)) {
        return false;
    }
    if (job->AccessCount != request->AccessCount || job->DependencyCount != request->DependencyCount) {
        return false;
    }
    for (i = 0; i < job->AccessCount; i++) {
        if (accesses[i].Request.Mode != request->Accesses[i].Mode ||
            !GraphicsObjectRefEqual(&accesses[i].Request.Object, &request->Accesses[i].Object)) {
            return false;
        }
    }
    for (i = 0; i < job->DependencyCount; i++) {
        if (!GraphicsObjectRefEqual(&job->Arrays.Dependencies[i], &request->Dependencies[i])) {
            return false;
        }
    }
    return memcmp(job->Key, request->Key, GRAPHICS_JOB_KEY_BYTES) == 0;
}

/**
 * @brief Find the job accepted with a request ID, including one whose public
 *        completion was released while the job still runs.
 * @return The table index, or MaxJobs when no job has that ID.
 */
static uint32_t
__FindRequest(
    _In_    struct GraphicsService*     service,
    _In_    struct GraphicsSessionSlot* session,
    _In_    uint64_t                    requestId)
{
    struct GraphicsJobSlot* job;
    uint32_t                i;

    for (i = 0; i < service->Info.Resources.MaxJobs; i++) {
        job = &session->Resources.Jobs[i];
        if (job->State != GraphicsJobFree && job->RequestId == requestId) {
            return i;
        }
    }
    return service->Info.Resources.MaxJobs;
}

/**
 * @brief Answer a submission whose request ID is already recorded.
 * @return OS_EOK with the original completion for an identical retry,
 *         OS_EPROTOCOL for a changed retry, or OS_ENOENT when the completion
 *         was released.
 */
static oserr_t
__ReplaySubmit(
    _In_    const struct GraphicsJobSlot*    job,
    _In_    uint32_t                         index,
    _In_    const struct GraphicsJobRequest* request,
    _In_    GraphicsPrepareJobFn             prepare,
    _Out_   struct GraphicsObjectRef*        completionOut)
{
    if (!__SameRequest(job, request, prepare)) {
        return OS_EPROTOCOL;
    }
    if (!job->Public) {
        return OS_ENOENT;
    }
    __CompletionReference(job, index, completionOut);
    return OS_EOK;
}

/**
 * @brief Choose a free job entry and clear it for staging.
 * The entry keeps its arrays and its libos scratch. It stays free, so a failed
 * admission leaves nothing a scan could find.
 * @return OS_EOK, OS_EBUSY when the table is full, or OS_EOVERFLOW when no
 *         object generation is left.
 */
static oserr_t
__ReserveEntry(
    _In_    struct GraphicsService*     service,
    _In_    struct GraphicsSessionSlot* session,
    _Out_   struct __Admission*         admission)
{
    struct GraphicsJobSlot*  job;
    struct GraphicsJobArrays arrays;
    uint32_t                 i;

    for (i = 0; i < service->Info.Resources.MaxJobs; i++) {
        if (session->Resources.Jobs[i].State == GraphicsJobFree) {
            break;
        }
    }
    if (i == service->Info.Resources.MaxJobs) {
        return OS_EBUSY;
    }
    if (!service->NextObjectGeneration) {
        return OS_EOVERFLOW;
    }

    job = &session->Resources.Jobs[i];
    arrays = job->Arrays;
    memset(job, 0, sizeof(*job));
    job->Arrays = arrays;
    job->Access.Scratch = arrays.Scratch;
    admission->Job = job;
    admission->Index = i;
    return OS_EOK;
}

/**
 * @brief Resolve one access to the buffer slot and, for a mapping, the mapping
 *        slot it reaches. Takes no reference.
 * @return OS_EOK, OS_ENOENT for an unknown reference or type, OS_ENOTSUPPORTED
 *         for a mapping without memory callbacks, or OS_EBUSY while the buffer
 *         has CPU access active or ending.
 */
static oserr_t
__ResolveAccess(
    _In_    struct GraphicsService*         service,
    _In_    struct GraphicsSessionSlot*     session,
    _In_    const struct GraphicsJobAccess* access,
    _Out_   struct GraphicsJobAccessRecord* recordOut)
{
    struct GraphicsBufferSlot*  buffer = NULL;
    struct GraphicsMappingSlot* mapping = NULL;
    oserr_t                     status;

    if (access->Object.Type == GraphicsObjectMapping) {
        status = GraphicsFindMapping(service, session, &access->Object, &mapping);
        if (status != OS_EOK) {
            return status;
        }
        // A mapping keeps its buffer's storage alive, also after the buffer's
        // own reference was released, so the job can still reach it.
        buffer = mapping->Buffer;
    } else {
        status = GraphicsFindBuffer(service, session, &access->Object, &buffer);
        if (status != OS_EOK) {
            return status;
        }
    }

    // A local task may still touch the bytes through its CPU view.
    if (buffer->Cpu.State != GraphicsCpuIdle) {
        return OS_EBUSY;
    }
    recordOut->Request = *access;
    recordOut->Buffer = buffer;
    recordOut->Mapping = mapping;
    return OS_EOK;
}

static oserr_t
__ResolveAccesses(
    _In_    struct GraphicsService*          service,
    _In_    struct GraphicsSessionSlot*      session,
    _In_    const struct GraphicsJobRequest* request,
    _InOut_ struct __Admission*              admission)
{
    struct GraphicsJobSlot* job = admission->Job;
    uint32_t                i;
    oserr_t                 status;

    status = GraphicsFindContext(service, session, &request->Context, &job->Context);
    if (status != OS_EOK) {
        return status;
    }
    if (job->Context->State != GraphicsSlotActive) {
        return OS_EBUSY;
    }

    // A session job may reach every mapped buffer, and a local task may still
    // touch the bytes of any buffer that has a CPU interval. Mapped or not is
    // not looked at, so this stays one comparison.
    if (request->Form == GraphicsJobFormSession && session->Resources.CpuIntervals != 0) {
        return OS_EBUSY;
    }
    for (i = 0; i < request->AccessCount; i++) {
        status = __ResolveAccess(service, session, &request->Accesses[i], &job->Arrays.Accesses[i]);
        if (status != OS_EOK) {
            return status;
        }
    }
    return OS_EOK;
}

/**
 * @brief Look at one explicit dependency. A completion that has already ended
 *        is recorded by its result. A pending one gets a fence reference that
 *        progress polls and releases.
 * @return OS_EOK, OS_ENOENT for an unknown or released completion, or a pool
 *         error. On error no reference was taken for this dependency.
 */
static oserr_t
__ResolveDependency(
    _In_    struct GraphicsService*         service,
    _In_    struct GraphicsSessionSlot*     session,
    _In_    const struct GraphicsObjectRef* reference,
    _InOut_ struct GraphicsJobSlot*         job,
    _In_    uint32_t                        index)
{
    struct GraphicsJobSlot* dependency;
    OSFenceReference_t*     fence = &job->Arrays.DependencyFences[index];
    oserr_t                 result;
    oserr_t                 status;

    // Only an already accepted completion can be found. The new job's own
    // entry is still free, so forward and self dependencies cannot form.
    memset(fence, 0, sizeof(*fence));
    status = GraphicsFindCompletion(service, session, reference, &dependency);
    if (status != OS_EOK) {
        return status;
    }
    job->Arrays.Dependencies[index] = *reference;
    status = OSFencePoolPoll(&service->Resources.Pool, &dependency->Completion, &result);
    if (status == OS_EOK) {
        if (job->DependencyResult == OS_EOK) {
            job->DependencyResult = result;
        }
        return OS_EOK;
    }
    if (status != OS_EINPROGRESS) {
        return status;
    }
    status = OSFencePoolAcquire(&service->Resources.Pool, &dependency->Completion);
    if (status != OS_EOK) {
        return status;
    }
    *fence = dependency->Completion;
    return OS_EOK;
}

static oserr_t
__ResolveDependencies(
    _In_    struct GraphicsService*          service,
    _In_    struct GraphicsSessionSlot*      session,
    _In_    const struct GraphicsJobRequest* request,
    _InOut_ struct __Admission*              admission)
{
    oserr_t status;

    while (admission->DependenciesResolved < request->DependencyCount) {
        status = __ResolveDependency(
            service,
            session,
            &request->Dependencies[admission->DependenciesResolved],
            admission->Job,
            admission->DependenciesResolved
        );
        if (status != OS_EOK) {
            return status;
        }
        admission->DependenciesResolved++;
    }
    return OS_EOK;
}

/**
 * @brief Take the job's completion fence and a second reference for the job
 *        entry. The first one is published, the second one is polled.
 * @return OS_EOK, or a pool error. On error the admission record and
 *         Job->Completion show what was taken, and __GiveBack returns it.
 */
static oserr_t
__ReserveCompletion(
    _In_    struct GraphicsService* service,
    _InOut_ struct __Admission*     admission)
{
    oserr_t status;

    status = OSFencePoolTryTake(&service->Resources.Pool, &admission->Producer);
    if (status != OS_EOK) {
        return status;
    }
    status = OSFencePoolAcquire(&service->Resources.Pool, &admission->Producer);
    if (status != OS_EOK) {
        return status;
    }
    admission->Job->Completion = admission->Producer;
    return OS_EOK;
}

/**
 * @brief Hand the resolved accesses to the typed extension, in client order.
 * @return OS_EOK with Job->BackendJob set, or the Prepare error with nothing
 *         prepared.
 */
static oserr_t
__PrepareJob(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsJobRequest* request,
    _In_    GraphicsPrepareJobFn             prepare,
    _In_    const void*                      command,
    _InOut_ struct __Admission*              admission)
{
    struct GraphicsJobSlot*         job = admission->Job;
    struct GraphicsResolvedAccess*  resolved = service->Resources.PrepareAccesses;
    struct GraphicsJobAccessRecord* record;
    struct GraphicsJobResources     resources;
    uint32_t                        i;

    for (i = 0; i < request->AccessCount; i++) {
        record = &job->Arrays.Accesses[i];
        resolved[i].Storage = record->Buffer->Storage;
        resolved[i].Size = record->Buffer->Size;
        resolved[i].Mode = record->Request.Mode;
        resolved[i].GpuAddress = record->Mapping != NULL ? record->Mapping->Address : 0;
        resolved[i].BackendMapping = record->Mapping != NULL ? record->Mapping->BackendMapping : NULL;
    }
    resources.Context = job->Context->BackendContext;
    resources.Accesses = resolved;
    resources.AccessCount = request->AccessCount;
    return prepare(service->Backend.Device, &resources, command, &job->BackendJob);
}

static enum OSBufferAccessMode
__ReservationMode(
    _In_    enum GraphicsAccessMode mode)
{
    if (mode == GraphicsAccessRead) {
        return OSBufferAccessRead;
    }
    return mode == GraphicsAccessOverwrite ? OSBufferAccessOverwrite : OSBufferAccessWrite;
}

/**
 * @brief Publish every access of the job through libos in one step.
 * libos merges accesses that reach the same reservation, so a buffer named
 * twice, or once directly and once through its mapping, is tracked once.
 * A session job publishes only on the session reservation, as Overwrite. It
 * never reads it, so a failed earlier session job does not make it fail, and
 * list jobs never publish there, so its failure reaches no list job. Its order
 * against other jobs comes from progress (see __EarlierJobBlocks).
 * @return OS_EOK with the producer moved into the libos job, or the libos error
 *         with nothing published.
 */
static oserr_t
__PublishJob(
    _In_    struct GraphicsService*          service,
    _In_    struct GraphicsSessionSlot*      session,
    _In_    const struct GraphicsJobRequest* request,
    _InOut_ struct __Admission*              admission)
{
    struct GraphicsJobSlot*  job = admission->Job;
    OSBufferAccessRequest_t* requests = service->Resources.PublishRequests;
    uint32_t                 count = request->AccessCount;
    uint32_t                 i;

    if (request->Form == GraphicsJobFormSession) {
        requests[0].Buffer = &session->Resources.SessionReservation;
        requests[0].Mode = OSBufferAccessOverwrite;
        count = 1;
    } else {
        for (i = 0; i < count; i++) {
            requests[i].Buffer = &job->Arrays.Accesses[i].Buffer->Reservation;
            requests[i].Mode = __ReservationMode(job->Arrays.Accesses[i].Request.Mode);
        }
    }
    return OSBufferAccessTryPublish(
        &service->Resources.Pool,
        1,
        requests,
        count,
        &admission->Producer,
        &job->Access
    );
}

/** True when no earlier access of the job reaches the same buffer slot. */
static bool
__FirstBufferUse(
    _In_    const struct GraphicsJobSlot* job,
    _In_    uint32_t                      index)
{
    uint32_t i;

    for (i = 0; i < index; i++) {
        if (job->Arrays.Accesses[i].Buffer == job->Arrays.Accesses[index].Buffer) {
            return false;
        }
    }
    return true;
}

/** True when the access names a mapping that no earlier access named. */
static bool
__FirstMappingUse(
    _In_    const struct GraphicsJobSlot* job,
    _In_    uint32_t                      index)
{
    uint32_t i;

    if (job->Arrays.Accesses[index].Mapping == NULL) {
        return false;
    }
    for (i = 0; i < index; i++) {
        if (job->Arrays.Accesses[i].Mapping == job->Arrays.Accesses[index].Mapping) {
            return false;
        }
    }
    return true;
}

void
GraphicsJobAddUses(
    _InOut_ struct GraphicsJobSlot* job)
{
    uint32_t i;

    job->Context->PendingJobs++;
    if (job->Form == GraphicsJobFormSession) {
        return;
    }
    for (i = 0; i < job->AccessCount; i++) {
        if (__FirstBufferUse(job, i)) {
            job->Arrays.Accesses[i].Buffer->PendingJobs++;
        }
        if (__FirstMappingUse(job, i)) {
            job->Arrays.Accesses[i].Mapping->PendingJobs++;
        }
    }
}

void
GraphicsJobDropUses(
    _InOut_ struct GraphicsSessionSlot* session,
    _InOut_ struct GraphicsJobSlot*     job)
{
    struct GraphicsSessionResources* resources = &session->Resources;
    uint32_t                         i;

    job->Context->PendingJobs--;
    if (job->Form == GraphicsJobFormSession) {
        // Progress starts a session job only after every earlier job of the
        // session has ended, so session jobs end in serial order. Another
        // order would break the counts of GraphicsMappingSessionUses.
        if (job->SessionSerial != resources->SessionJobsEnded + 1) {
            ERROR("graphics: session job %llu ended after session job %llu",
                (unsigned long long)job->SessionSerial,
                (unsigned long long)resources->SessionJobsEnded);
        }
        resources->SessionJobsEnded = job->SessionSerial;
        return;
    }
    for (i = 0; i < job->AccessCount; i++) {
        if (__FirstBufferUse(job, i)) {
            job->Arrays.Accesses[i].Buffer->PendingJobs--;
        }
        if (__FirstMappingUse(job, i)) {
            job->Arrays.Accesses[i].Mapping->PendingJobs--;
        }
    }
}

/**
 * @brief Make a published job visible and count it on everything it uses.
 * Runs after publication and cannot fail.
 */
static void
__RecordJob(
    _InOut_ struct GraphicsService*          service,
    _InOut_ struct GraphicsSessionSlot*      session,
    _In_    const struct GraphicsJobRequest* request,
    _In_    GraphicsPrepareJobFn             prepare,
    _InOut_ struct __Admission*              admission)
{
    struct GraphicsJobSlot* job = admission->Job;

    job->RequestId = request->RequestId;
    job->Form = request->Form;
    if (request->Form == GraphicsJobFormSession) {
        // Numbered only here, after publication, so a rejected job uses no
        // serial number and the numbers of accepted session jobs have no gaps.
        session->Resources.SessionJobsAccepted++;
        job->SessionSerial = session->Resources.SessionJobsAccepted;
    }
    job->ContextRef = request->Context;
    memcpy(job->Key, request->Key, GRAPHICS_JOB_KEY_BYTES);
    job->Prepare = prepare;
    job->AccessCount = request->AccessCount;
    job->DependencyCount = request->DependencyCount;
    job->Generation = service->NextObjectGeneration++;
    job->Public = true;
    job->State = GraphicsJobWaiting;
    GraphicsJobAddUses(job);
    session->Resources.LastSubmissionId = request->RequestId;

    // The record shows the job before the client gets the answer, so a
    // reader never sees a request ID the client knows but the record does not.
    GraphicsProgressRecordUpdate(service, session);
}

/**
 * @brief Give back everything a failed admission took, in reverse order.
 * Publication has not happened, so no other job can know about the fences and
 * the backend never started the job. Releasing references that this admission
 * took itself cannot fail on a sound pool, and there is nothing further to undo.
 */
static void
__GiveBack(
    _In_    struct GraphicsService* service,
    _InOut_ struct __Admission*     admission)
{
    struct GraphicsJobSlot* job = admission->Job;
    OSFenceReference_t*     fence;
    uint32_t                i;

    if (job->BackendJob != NULL) {
        service->Backend.Jobs->Destroy(service->Backend.Device, job->BackendJob);
        job->BackendJob = NULL;
    }
    if (job->Completion.Generation != 0) {
        (void)OSFencePoolRelease(&service->Resources.Pool, &job->Completion);
    }
    if (admission->Producer.Generation != 0) {
        (void)OSFencePoolRelease(&service->Resources.Pool, &admission->Producer);
    }
    for (i = 0; i < admission->DependenciesResolved; i++) {
        fence = &job->Arrays.DependencyFences[i];
        if (fence->Generation != 0) {
            (void)OSFencePoolRelease(&service->Resources.Pool, fence);
        }
    }
}

/**
 * @brief Run the admission steps that take something, in order.
 * @return OS_EOK when the job is published. On error the caller gives back
 *         what the admission record shows was taken.
 */
static oserr_t
__Admit(
    _In_    struct GraphicsService*          service,
    _In_    struct GraphicsSessionSlot*      session,
    _In_    const struct GraphicsJobRequest* request,
    _In_    GraphicsPrepareJobFn             prepare,
    _In_    const void*                      command,
    _InOut_ struct __Admission*              admission)
{
    oserr_t status;

    status = __ResolveAccesses(service, session, request, admission);
    if (status != OS_EOK) {
        return status;
    }
    status = __ResolveDependencies(service, session, request, admission);
    if (status != OS_EOK) {
        return status;
    }
    status = __ReserveCompletion(service, admission);
    if (status != OS_EOK) {
        return status;
    }
    status = __PrepareJob(service, request, prepare, command, admission);
    if (status != OS_EOK) {
        return status;
    }

    // Publication is the acceptance boundary. Later jobs can depend on the
    // completion from here on, so nothing after this step may fail.
    return __PublishJob(service, session, request, admission);
}

oserr_t
GraphicsJobSubmit(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* sessionRef,
    _In_    const struct GraphicsJobRequest* request,
    _In_    GraphicsPrepareJobFn             prepare,
    _In_    const void*                      command,
    _Out_   struct GraphicsObjectRef*        completionOut)
{
    struct __Admission          admission = { 0 };
    struct GraphicsSessionSlot* session;
    uint32_t                    index;
    oserr_t                     status;

    status = GraphicsFindSession(service, caller, sessionRef, &session);
    if (status != OS_EOK) {
        return status;
    }
    if (service->Backend.Jobs == NULL) {
        return OS_ENOTSUPPORTED;
    }
    if (session->State != GraphicsSlotActive || service->Stopping) {
        return OS_EBUSY;
    }
    status = __CheckRequest(service, request, prepare);
    if (status != OS_EOK) {
        return status;
    }

    // Look for an earlier result before checking references or the table. An
    // identical retry must succeed even when the table is full.
    index = __FindRequest(service, session, request->RequestId);
    if (index != service->Info.Resources.MaxJobs) {
        return __ReplaySubmit(&session->Resources.Jobs[index], index, request, prepare, completionOut);
    }
    if (request->RequestId <= session->Resources.LastSubmissionId) {
        return OS_ENOENT;
    }

    status = __ReserveEntry(service, session, &admission);
    if (status != OS_EOK) {
        return status;
    }
    status = __Admit(service, session, request, prepare, command, &admission);
    if (status != OS_EOK) {
        __GiveBack(service, &admission);
        return status;
    }
    __RecordJob(service, session, request, prepare, &admission);
    __CompletionReference(admission.Job, admission.Index, completionOut);

    // The job is accepted, so the answer stays OS_EOK whatever the first
    // start attempt gives. A poll error leaves the job waiting. Progress
    // polls again on its next call and returns that error to the module.
    status = GraphicsJobStartAccepted(service, session, admission.Job);
    if (status != OS_EOK) {
        WARNING("graphics: job %llu was accepted, its first start attempt failed: %u",
            (unsigned long long)request->RequestId, status);
    }
    return OS_EOK;
}
