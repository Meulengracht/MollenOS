/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "private.h"
#include <stdlib.h>

static bool
__ValidMemory(
    _In_    const struct GraphicsBackend* backend)
{
    const struct GraphicsMemoryOps* memory = backend->Memory;

    // Memory callbacks are optional. A mapping always binds existing buffer
    // storage, so they are only usable together with storage callbacks.
    if (memory == NULL) {
        return true;
    }
    if (backend->Storage == NULL) {
        return false;
    }
    return memory->Bind != NULL && memory->Unbind != NULL;
}

static bool
__ValidClientViews(
    _In_    const struct GraphicsStorageOps* storage)
{
    // Client client view callbacks are optional. A table that is given must be complete,
    // because a token that can be exported must also be revoked.
    if (storage->ClientViews == NULL) {
        return true;
    }
    return storage->ClientViews->Export != NULL && storage->ClientViews->Revoke != NULL;
}

static bool
__ValidJobLimits(
    _In_    const struct GraphicsResourceLimits* limits)
{
    if (!limits->MaxJobs || limits->MaxJobs > GRAPHICS_MAX_JOBS) {
        return false;
    }
    if (!limits->MaxJobAccesses || limits->MaxJobAccesses > GRAPHICS_MAX_JOB_ACCESSES) {
        return false;
    }
    return limits->MaxJobDependencies <= GRAPHICS_MAX_JOB_DEPENDENCIES;
}

bool
GraphicsValidResources(
    _In_    const struct GraphicsDeviceInfo* info,
    _In_    const struct GraphicsBackend*    backend)
{
    const struct GraphicsResourceLimits* limits = &info->Resources;
    const struct GraphicsStorageOps* storage = backend->Storage;

    if (!__ValidMemory(backend)) {
        return false;
    }
    if (storage == NULL && backend->Jobs == NULL) {
        return limits->MaxBuffers == 0 && limits->MaxJobs == 0 &&
            limits->MaxBufferBytes == 0 && limits->MaxSessionBytes == 0 &&
            limits->MaxJobAccesses == 0 && limits->MaxJobDependencies == 0;
    }
    if (storage == NULL || backend->Jobs == NULL) {
        return false;
    }
    if (storage->Create == NULL || storage->Destroy == NULL) {
        return false;
    }
    if (storage->BeginCpu == NULL || storage->EndCpu == NULL) {
        return false;
    }
    if (!__ValidClientViews(storage)) {
        return false;
    }
    if (backend->Jobs->Start == NULL || backend->Jobs->Poll == NULL ||
        backend->Jobs->Destroy == NULL) {
        return false;
    }
    if (!limits->MaxBuffers || limits->MaxBuffers > GRAPHICS_MAX_BUFFERS) {
        return false;
    }
    if (!__ValidJobLimits(limits)) {
        return false;
    }
    if (!limits->MaxBufferBytes || limits->MaxBufferBytes > GRAPHICS_MAX_BUFFER_BYTES) {
        return false;
    }
    return limits->MaxSessionBytes >= limits->MaxBufferBytes &&
        limits->MaxSessionBytes <= limits->MaxBufferBytes * limits->MaxBuffers;
}

/**
 * @brief Allocate a zeroed array that may legally be empty.
 * @param count Number of elements. Zero gives a NULL array, which is no error.
 * @param size Size of one element.
 * @param statusOut Receives OS_EOK, or OS_EOOM when a nonempty array cannot be
 *                  allocated.
 * @return The array, or NULL when it is empty or could not be allocated.
 */
static void*
__AllocateArray(
    _In_    size_t   count,
    _In_    size_t   size,
    _Out_   oserr_t* statusOut)
{
    void* array;

    *statusOut = OS_EOK;
    if (count == 0) {
        return NULL;
    }
    array = calloc(count, size);
    if (array == NULL) {
        *statusOut = OS_EOOM;
    }
    return array;
}

/**
 * @brief Return the start of one entry's part of a shared array.
 * @return NULL when the shared array is empty, so no offset is ever applied to
 *         a NULL pointer.
 */
static void*
__Slice(
    _In_    void*  array,
    _In_    size_t index,
    _In_    size_t width,
    _In_    size_t size)
{
    if (array == NULL) {
        return NULL;
    }
    return (uint8_t*)array + index * width * size;
}

/**
 * The fence pool must never run out for a request that the limits allow. A
 * shortage would only make admission or CPU begin return OS_EBUSY, because
 * nothing after acceptance takes a fence, but such a failure would be spurious.
 *
 * Count the fences that can be alive in one session:
 * - One completion for every job table entry in use (MaxJobs).
 * - One CPU interval completion for every buffer (MaxBuffers). After the
 *   interval ends, the buffer's reservation keeps it until collection reclaims
 *   the reservation.
 *
 * No other fence stays alive, for these reasons:
 * - Admission and progress keep a reference only to a fence that has not
 *   ended. An explicit dependency that has already ended is recorded by its
 *   result, and libos records ended buffer users the same way.
 * - Fences end only during progress. Progress then releases every reference
 *   that waiting jobs hold to ended fences, before it collects anything.
 * - A job table entry is freed only by collection, which then reclaims every
 *   buffer reservation of the session in the same pass. A buffer with CPU
 *   access is skipped there, but beginning CPU access already removed every
 *   ended job from its reservation.
 * - The session reservation holds the completion of the newest session job.
 *   While that job's entry is in use, its fence is one of the MaxJobs above.
 *   Collection reclaims the session reservation right after it frees job
 *   entries, in the same pass, so the fence never outlives its entry.
 * - Waits of every kind hold no fence. A wait on jobs by request ID reads the
 *   job table and holds no completion, so it keeps no job entry, and no
 *   fence, in use.
 * - A session job holds at most one libos dependency: the previous session
 *   job, while that one has not ended. Its entry is then still in use, so
 *   its fence is already counted.
 *
 * Fences are never shared between sessions, so the pool holds this count for
 * every session.
 */
static uint32_t
__PoolCapacity(
    _In_    const struct GraphicsService* service)
{
    const struct GraphicsResourceLimits* limits = &service->Info.Resources;

    return service->Info.MaxSessions * (limits->MaxJobs + limits->MaxBuffers);
}

static oserr_t
__InitializePool(
    _InOut_ struct GraphicsService* service)
{
    uint32_t capacity = __PoolCapacity(service);
    size_t   size = OSFencePoolSize(capacity);
    oserr_t  status;

    service->Resources.PoolStorage = calloc(1, size);
    if (service->Resources.PoolStorage == NULL) {
        return OS_EOOM;
    }
    status = OSFencePoolInitialize(service->Resources.PoolStorage, size, 0, capacity);
    if (status != OS_EOK) {
        return status;
    }
    return OSFencePoolBind(service->Resources.PoolStorage, size, &service->Resources.Pool);
}

/**
 * A job holds at most one reader entry in a reservation, and a CPU interval
 * begins only when no job uses the buffer. Buffers are never shared between
 * sessions, so MaxJobs reader entries cover every reader that can be pending.
 * A new read then never fails because the reader entries are full. Session
 * jobs never publish on buffer reservations, so they take no reader entries.
 */
static oserr_t
__InitializeBuffers(
    _InOut_ struct GraphicsService* service)
{
    uint32_t                   readers = service->Info.Resources.MaxJobs;
    size_t                     count = (size_t)service->Info.MaxSessions * service->Info.Resources.MaxBuffers;
    size_t                     size = OSBufferReservationSize(readers);
    OSBufferIdentity_t         identity = { .Buffer = 1, .Generation = 1 };
    struct GraphicsBufferSlot* buffer;
    size_t                     i;
    oserr_t                    status;

    service->Resources.Buffers = calloc(count, sizeof(*service->Resources.Buffers));
    if (service->Resources.Buffers == NULL) {
        return OS_EOOM;
    }
    for (i = 0; i < count; i++) {
        buffer = &service->Resources.Buffers[i];
        buffer->ReservationStorage = calloc(1, size);
        if (buffer->ReservationStorage == NULL) {
            return OS_EOOM;
        }
        // These identities are private to this core. No imported aliases exist
        // yet, so each table entry has one distinct reservation for its lifetime.
        identity.Region = (unsigned int)i;
        status = OSBufferReservationInitialize(buffer->ReservationStorage, size, &identity, readers);
        if (status != OS_EOK) {
            return status;
        }
        status = OSBufferReservationBind(buffer->ReservationStorage, size, &buffer->Reservation);
        if (status != OS_EOK) {
            return status;
        }
    }
    return OS_EOK;
}

/**
 * Size of the libos dependency scratch of one job. For each unique buffer,
 * libos stores one entry for every other job that still uses it: the pending
 * writer and, for a write, the pending readers. Those are distinct jobs of the
 * same session, so each buffer needs at most MaxJobs - 1 entries.
 *
 * A session job publishes one request, on the session reservation, and needs
 * one request entry. MaxJobAccesses is at least 1. It stores at most one
 * dependency: the previous session job, if that one has not ended. Then its
 * entry is in use too, so MaxJobs is at least 2 and the scratch has room. With
 * MaxJobs 1 the previous session job has always ended, because its entry had
 * to be freed first, and an ended job needs no entry.
 */
static size_t
__BufferDependencyCapacity(
    _In_    const struct GraphicsResourceLimits* limits)
{
    return (size_t)limits->MaxJobAccesses * (limits->MaxJobs - 1);
}

static oserr_t
__AllocateJobArrays(
    _InOut_ struct GraphicsService* service)
{
    struct GraphicsResourceStorage*      storage = &service->Resources;
    const struct GraphicsResourceLimits* limits = &service->Info.Resources;
    size_t                               jobCount = (size_t)service->Info.MaxSessions * limits->MaxJobs;
    size_t                               accessCount = jobCount * limits->MaxJobAccesses;
    size_t                               dependencyCount = jobCount * limits->MaxJobDependencies;
    size_t                               scratchCount = jobCount * __BufferDependencyCapacity(limits);
    oserr_t                              status;

    storage->Jobs = __AllocateArray(jobCount, sizeof(*storage->Jobs), &status);
    if (status != OS_EOK) {
        return status;
    }
    storage->JobAccesses = __AllocateArray(accessCount, sizeof(*storage->JobAccesses), &status);
    if (status != OS_EOK) {
        return status;
    }
    storage->JobDependencies = __AllocateArray(dependencyCount, sizeof(*storage->JobDependencies), &status);
    if (status != OS_EOK) {
        return status;
    }
    storage->JobDependencyFences = __AllocateArray(
        dependencyCount,
        sizeof(*storage->JobDependencyFences),
        &status
    );
    if (status != OS_EOK) {
        return status;
    }
    storage->JobRequests = __AllocateArray(accessCount, sizeof(*storage->JobRequests), &status);
    if (status != OS_EOK) {
        return status;
    }
    storage->JobBufferDependencies = __AllocateArray(
        scratchCount,
        sizeof(*storage->JobBufferDependencies),
        &status
    );
    if (status != OS_EOK) {
        return status;
    }
    storage->PrepareAccesses = __AllocateArray(
        limits->MaxJobAccesses,
        sizeof(*storage->PrepareAccesses),
        &status
    );
    if (status != OS_EOK) {
        return status;
    }
    storage->PublishRequests = __AllocateArray(
        limits->MaxJobAccesses,
        sizeof(*storage->PublishRequests),
        &status
    );
    return status;
}

static oserr_t
__InitializeJobs(
    _InOut_ struct GraphicsService* service)
{
    struct GraphicsResourceStorage*      storage = &service->Resources;
    const struct GraphicsResourceLimits* limits = &service->Info.Resources;
    size_t                               jobCount = (size_t)service->Info.MaxSessions * limits->MaxJobs;
    size_t                               scratchWidth = __BufferDependencyCapacity(limits);
    struct GraphicsJobArrays*            arrays;
    size_t                               i;
    oserr_t                              status;

    status = __AllocateJobArrays(service);
    if (status != OS_EOK) {
        return status;
    }

    // Give every job entry its fixed part of the shared arrays. Admission and
    // progress only ever use these parts, and never allocate.
    for (i = 0; i < jobCount; i++) {
        arrays = &storage->Jobs[i].Arrays;
        arrays->Accesses = __Slice(storage->JobAccesses, i, limits->MaxJobAccesses, sizeof(*arrays->Accesses));
        arrays->Dependencies = __Slice(
            storage->JobDependencies, i, limits->MaxJobDependencies, sizeof(*arrays->Dependencies)
        );
        arrays->DependencyFences = __Slice(
            storage->JobDependencyFences, i, limits->MaxJobDependencies, sizeof(*arrays->DependencyFences)
        );
        arrays->Scratch.Buffers = __Slice(
            storage->JobRequests, i, limits->MaxJobAccesses, sizeof(*arrays->Scratch.Buffers)
        );
        arrays->Scratch.BufferCapacity = limits->MaxJobAccesses;
        arrays->Scratch.Dependencies = __Slice(
            storage->JobBufferDependencies, i, scratchWidth, sizeof(*arrays->Scratch.Dependencies)
        );
        arrays->Scratch.DependencyCapacity = scratchWidth;
        storage->Jobs[i].Access.Scratch = arrays->Scratch;
    }
    return OS_EOK;
}

static oserr_t
__InitializeMappings(
    _InOut_ struct GraphicsService* service)
{
    uint32_t capacity = __GraphicsMappingCapacity(service);
    size_t   mappingCount = (size_t)service->Info.MaxSessions * capacity;

    // Only a backend with memory callbacks gets a mapping table.
    if (service->Backend.Memory == NULL) {
        return OS_EOK;
    }
    service->Resources.Mappings = calloc(mappingCount, sizeof(*service->Resources.Mappings));
    if (service->Resources.Mappings == NULL) {
        return OS_EOOM;
    }
    return OS_EOK;
}

/**
 * Give every session its session reservation. Only session jobs publish on it,
 * always as Overwrite, so it never records a reader. libos needs a nonzero
 * reader count, so it gets one entry. Its identity uses buffer number 2, and
 * buffer reservations use 1, so libos never treats it as a buffer.
 */
static oserr_t
__InitializeSessionReservations(
    _InOut_ struct GraphicsService* service)
{
    size_t                           size = OSBufferReservationSize(1);
    OSBufferIdentity_t               identity = { .Buffer = 2, .Generation = 1 };
    struct GraphicsSessionResources* resources;
    uint32_t                         i;
    oserr_t                          status;

    for (i = 0; i < service->Info.MaxSessions; i++) {
        resources = &service->Sessions[i].Resources;
        resources->SessionReservationStorage = calloc(1, size);
        if (resources->SessionReservationStorage == NULL) {
            return OS_EOOM;
        }
        identity.Region = i;
        status = OSBufferReservationInitialize(resources->SessionReservationStorage, size, &identity, 1);
        if (status != OS_EOK) {
            return status;
        }
        status = OSBufferReservationBind(
            resources->SessionReservationStorage,
            size,
            &resources->SessionReservation
        );
        if (status != OS_EOK) {
            return status;
        }
    }
    return OS_EOK;
}

static oserr_t
__InitializeWaits(
    _InOut_ struct GraphicsService* service)
{
    oserr_t status;

    service->Resources.Waits = __AllocateArray(
        GraphicsWaitCapacity(service),
        sizeof(*service->Resources.Waits),
        &status
    );
    return status;
}

/**
 * Each session's progress record has one reader entry for every session slot
 * of the service. Without progress records the array stays empty.
 */
static oserr_t
__InitializeProgressReaders(
    _InOut_ struct GraphicsService* service)
{
    oserr_t status = OS_EOK;

    if (!__GraphicsHasProgressRecords(service)) {
        return OS_EOK;
    }
    service->Resources.ProgressReaders = __AllocateArray(
        (size_t)service->Info.MaxSessions * service->Info.MaxSessions,
        sizeof(*service->Resources.ProgressReaders),
        &status
    );
    return status;
}

static void
__AssignSessionTables(
    _InOut_ struct GraphicsService* service)
{
    const struct GraphicsResourceLimits* limits = &service->Info.Resources;
    struct GraphicsSessionResources*     resources;
    uint32_t                             i;

    for (i = 0; i < service->Info.MaxSessions; i++) {
        resources = &service->Sessions[i].Resources;
        resources->Buffers = &service->Resources.Buffers[(size_t)i * limits->MaxBuffers];
        resources->Jobs = &service->Resources.Jobs[(size_t)i * limits->MaxJobs];
        resources->Mappings = __Slice(
            service->Resources.Mappings,
            i,
            __GraphicsMappingCapacity(service),
            sizeof(*resources->Mappings)
        );
        resources->Waits = __Slice(
            service->Resources.Waits,
            i,
            __GraphicsWaitCapacity(service),
            sizeof(*resources->Waits)
        );
        resources->Progress.Readers = __Slice(
            service->Resources.ProgressReaders,
            i,
            service->Info.MaxSessions,
            sizeof(*resources->Progress.Readers)
        );
    }
}

oserr_t
GraphicsResourcesInitialize(
    _InOut_ struct GraphicsService* service)
{
    oserr_t status;

    // A context-only service has no buffers, jobs or mappings.
    if (service->Backend.Storage == NULL) {
        return OS_EOK;
    }

    // Each step allocates its own tables. GraphicsResourcesDestroy frees what
    // was allocated when a later step fails.
    status = __InitializePool(service);
    if (status != OS_EOK) {
        return status;
    }
    status = __InitializeBuffers(service);
    if (status != OS_EOK) {
        return status;
    }
    status = __InitializeJobs(service);
    if (status != OS_EOK) {
        return status;
    }
    status = __InitializeMappings(service);
    if (status != OS_EOK) {
        return status;
    }
    status = __InitializeWaits(service);
    if (status != OS_EOK) {
        return status;
    }
    status = __InitializeSessionReservations(service);
    if (status != OS_EOK) {
        return status;
    }
    status = __InitializeProgressReaders(service);
    if (status != OS_EOK) {
        return status;
    }
    __AssignSessionTables(service);
    return OS_EOK;
}

void
GraphicsResourcesDestroy(
    _InOut_ struct GraphicsService* service)
{
    struct GraphicsResourceStorage* storage = &service->Resources;
    size_t                          count = (size_t)service->Info.MaxSessions * service->Info.Resources.MaxBuffers;
    size_t                          i;

    if (storage->Buffers != NULL) {
        for (i = 0; i < count; i++) {
            free(storage->Buffers[i].ReservationStorage);
        }
    }
    for (i = 0; i < service->Info.MaxSessions; i++) {
        free(service->Sessions[i].Resources.SessionReservationStorage);
    }
    free(storage->ProgressReaders);
    free(storage->PoolStorage);
    free(storage->PublishRequests);
    free(storage->PrepareAccesses);
    free(storage->JobBufferDependencies);
    free(storage->JobRequests);
    free(storage->JobDependencyFences);
    free(storage->JobDependencies);
    free(storage->JobAccesses);
    free(storage->Waits);
    free(storage->Mappings);
    free(storage->Jobs);
    free(storage->Buffers);
}

oserr_t
GraphicsPublishAccess(
    _In_    struct GraphicsService*    service,
    _In_    struct GraphicsBufferSlot* buffer,
    _In_    enum OSBufferAccessMode    mode,
    _InOut_ OSFenceReference_t*   completion,
    _InOut_ struct GraphicsAccess*     access)
{
    OSBufferAccessRequest_t request = { &buffer->Reservation, mode };

    access->Job.Scratch.Buffers = access->Requests;
    access->Job.Scratch.BufferCapacity = 1;
    access->Job.Scratch.Dependencies = access->Dependencies;
    access->Job.Scratch.DependencyCapacity = 2;
    return OSBufferAccessTryPublish(
        &service->Resources.Pool, 1, &request, 1, completion, &access->Job
    );
}
