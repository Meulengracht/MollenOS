/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The job record pool, the job queue, the steps of a job and the job
 * callbacks of the core.
 *
 * PrepareCommandList takes a record from a pool sized for every job slot of
 * every session. Start puts the record at the end of the one queue. The core
 * cannot be told "not yet", so the queue keeps the order itself. The GPU runs
 * one job at a time, binning and then rendering.
 *
 * Steps of the job at the head of the queue, while the GPU runs:
 * 1. Wait until no MMU flush is pending, so every mapping the job names is in
 *    the GPU's view of the page table.
 * 2. Begin a DMA use on each mapping the job names, without waiting. A list
 *    job names every mapping it uses. A session job names only the mappings
 *    of its lists and tile ranges (see GraphicsV3dHardwareOps), and the GPU
 *    may reach every other mapping of its session without a use. The DMA
 *    layer does any CPU cache work for the GPU here. The buffer storage comes
 *    from the GPU's DMA context (memory.c), so on the Raspberry Pi it is
 *    uncached and these uses do none. When the kernel answers busy, a client
 *    holds CPU access to one of the buffers: the uses that were begun are
 *    ended again, and the step is tried again on the next Advance. The job
 *    never holds some of its buffers while it waits for others, so a client
 *    that holds one buffer and waits for another cannot get stuck behind it.
 * 3. With a binning list: clear the overflow size, drop the GPU caches, write
 *    the tile memory and tile state registers, then the list start and end.
 *    The end write starts the binner.
 * 4. On OUT_OF_MEMORY: hand the binner the next free overflow chunk. When
 *    none is free, the binner can only be stopped by a reset, so the reset
 *    starts at once and the job ends with OS_EOOM.
 * 5. On BINNING_DONE, or at once for a job without a binning list: drop the
 *    GPU caches again, then write the render list start and end.
 * 6. On RENDER_DONE: give the chunks back, take the job off the queue and end
 *    its DMA uses. The DMA layer makes the GPU's writes visible to the CPU
 *    when the last use of a buffer ends.
 *
 * Poll answers OS_EINPROGRESS until every use of the job has ended. When
 * ending a use fails, the token stays active and Poll tries again on each
 * call. The job does not end before that, because the CPU must not touch a
 * buffer before its last use has ended. The GPU is already free, so the next
 * job is not held up by it.
 */
#include "private.h"
#include <os/syslog.h>
#include <stdlib.h>

oserr_t
GraphicsV3dQueueCreate(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ uint32_t                   jobCount)
{
    uint32_t i;

    backend->Jobs = calloc(jobCount, sizeof(*backend->Jobs));
    if (backend->Jobs == NULL) {
        return OS_EOOM;
    }
    backend->JobCount = jobCount;
    for (i = jobCount; i > 0; i--) {
        backend->Jobs[i - 1].Next = backend->FreeJobs;
        backend->FreeJobs = &backend->Jobs[i - 1];
    }
    return OS_EOK;
}

struct GraphicsV3dJob*
GraphicsV3dQueueRunning(
    _In_ struct GraphicsV3dBackend* backend)
{
    struct GraphicsV3dJob* job = backend->QueueHead;

    if (job != NULL && (job->Step == GraphicsV3dJobBinning || job->Step == GraphicsV3dJobRendering)) {
        return job;
    }
    return NULL;
}

/** @brief Keep the first failure of a job. */
static void
__Fail(
    _In_ struct GraphicsV3dJob* job,
    _In_ oserr_t                result)
{
    if (job->Result == OS_EOK) {
        job->Result = result;
    }
}

/**
 * @brief End every active DMA use of a job.
 * @return OS_EOK when none is active any more, or the error of the first end
 *         that failed. A failed token stays active for the next try.
 */
static oserr_t
__EndUses(
    _In_ struct GraphicsV3dJob* job)
{
    oserr_t  first = OS_EOK;
    oserr_t  status;
    uint32_t i;

    for (i = 0; i < job->UseCount; i++) {
        if (job->Uses[i].Use.Mapping == NULL) {
            continue;
        }
        status = DMAEndUse(&job->Uses[i].Use);
        if (status != OS_EOK && first == OS_EOK) {
            first = status;
        }
    }
    if (first != OS_EOK) {
        job->EndFailures++;
        if (job->EndFailures == 1) {
            ERROR("graphics-v3d-hardware: ending a device use of a job failed (%i), trying again later",
                (int)first);
        }
    }
    return first;
}

/** @brief Take the head job off the queue. */
static void
__Dequeue(
    _In_ struct GraphicsV3dBackend* backend)
{
    struct GraphicsV3dJob* job = backend->QueueHead;

    backend->QueueHead = job->Next;
    if (backend->QueueHead == NULL) {
        backend->QueueTail = NULL;
    }
    job->Next = NULL;
}

/**
 * @brief The GPU has stopped a job that is off the queue, or never started
 *        it. Give its chunks back, keep its first failure and end its uses.
 */
static void
__Finish(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ struct GraphicsV3dJob*     job,
    _In_ oserr_t                    result)
{
    if (job->Faults > 1) {
        ERROR("graphics-v3d-hardware: the job caused %u more MMU faults after the first",
            job->Faults - 1);
    }
    GraphicsV3dOverflowReturn(backend, job);
    __Fail(job, result);
    job->Step = GraphicsV3dJobStopped;
    if (__EndUses(job) == OS_EOK) {
        job->Step = GraphicsV3dJobDone;
    }
}

/** @brief Take the head job off the queue and finish it. */
static void
__Stop(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ oserr_t                    result)
{
    struct GraphicsV3dJob* job = backend->QueueHead;

    __Dequeue(backend);
    __Finish(backend, job, result);
}

/**
 * @brief Begin a DMA use on every mapping of a job, without waiting.
 * @return OS_EOK when every use is active. OS_EBUSY when a client holds
 *         conflicting CPU access: the uses begun are ended again where that
 *         works. Any other error is the job's failure.
 */
static oserr_t
__BeginUses(
    _In_ struct GraphicsV3dJob* job)
{
    oserr_t  status = OS_EOK;
    uint32_t i;

    for (i = 0; i < job->UseCount; i++) {
        // A token that stayed active after a failed end needs no new begin.
        if (job->Uses[i].Use.Mapping != NULL) {
            continue;
        }
        status = DMABeginUse(job->Uses[i].Mapping->Dma, &job->Uses[i].Use, SHMWaitNonBlocking, NULL);
        if (status != OS_EOK) {
            break;
        }
    }
    if (status == OS_EOK) {
        return OS_EOK;
    }

    // The job does not hold some buffers while it waits for others. A use
    // whose end fails stays active, and the next attempt keeps it.
    (void)__EndUses(job);
    if (status != OS_EBUSY) {
        ERROR("graphics-v3d-hardware: starting a device use of a job failed (%i)", (int)status);
    }
    return status;
}

/** @brief Drop the GPU's texture and slice caches before an executor starts. */
static oserr_t
__DropGpuCaches(
    _In_ struct GraphicsV3dBackend* backend)
{
    oserr_t status;

    status = GraphicsV3dWrite(backend, backend->Core, V3D_CORE_L2T_CONTROL, V3D_L2T_FLUSH);
    if (status != OS_EOK) {
        return status;
    }
    return GraphicsV3dWrite(backend, backend->Core, V3D_CORE_SLICE_CACHE_CONTROL, V3D_SLICE_CACHE_FLUSH_ALL);
}

/** @brief Start the binning executor (thread 0) on the job's binning list. */
static oserr_t
__StartBinning(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ struct GraphicsV3dJob*     job,
    _In_ uint64_t                   now)
{
    const struct GraphicsV3dHardwareJob* addresses = &job->Addresses;
    oserr_t                              status;

    // No overflow memory from an earlier job may carry over.
    status = GraphicsV3dWrite(backend, backend->Core, V3D_PTB_OVERFLOW_SIZE, 0);
    if (status != OS_EOK) {
        return status;
    }
    status = __DropGpuCaches(backend);
    if (status != OS_EOK) {
        return status;
    }
    if (addresses->TileAllocation.Length != 0) {
        status = GraphicsV3dWrite(backend, backend->Core, V3D_CLE_BINNING_TILE_MEMORY,
            addresses->TileAllocation.Address);
        if (status != OS_EOK) {
            return status;
        }
        status = GraphicsV3dWrite(backend, backend->Core, V3D_CLE_BINNING_TILE_MEMORY_SIZE,
            addresses->TileAllocation.Length);
        if (status != OS_EOK) {
            return status;
        }
    }
    if (addresses->TileState.Length != 0) {
        status = GraphicsV3dWrite(backend, backend->Core, V3D_CLE_BINNING_TILE_STATE,
            addresses->TileState.Address | V3D_CLE_TILE_STATE_ENABLE);
        if (status != OS_EOK) {
            return status;
        }
    }
    status = GraphicsV3dWrite(backend, backend->Core, V3D_CLE_BINNING_START, addresses->Binning.Start);
    if (status != OS_EOK) {
        return status;
    }
    // From here on the job runs, also when the end write reports a failure.
    job->Step = GraphicsV3dJobBinning;
    GraphicsV3dHangStart(job, now);
    return GraphicsV3dWrite(backend, backend->Core, V3D_CLE_BINNING_END, addresses->Binning.End);
}

/** @brief Start the render executor (thread 1) on the job's render list. */
static oserr_t
__StartRendering(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ struct GraphicsV3dJob*     job,
    _In_ uint64_t                   now)
{
    oserr_t status;

    status = __DropGpuCaches(backend);
    if (status != OS_EOK) {
        return status;
    }
    status = GraphicsV3dWrite(backend, backend->Core, V3D_CLE_RENDER_START, job->Addresses.Rendering.Start);
    if (status != OS_EOK) {
        return status;
    }
    job->Step = GraphicsV3dJobRendering;
    GraphicsV3dHangStart(job, now);
    return GraphicsV3dWrite(backend, backend->Core, V3D_CLE_RENDER_END, job->Addresses.Rendering.End);
}

/**
 * @brief Steps 1 to 3 (or 5) of a job at the head of the queue.
 * @return OS_EOK when the GPU runs the job, OS_EBUSY when it has to wait,
 *         OS_ECANCELLED when the job ended without the GPU, or the error of a
 *         register write.
 */
static oserr_t
__StartJob(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ struct GraphicsV3dJob*     job,
    _In_ uint64_t                   now)
{
    oserr_t status;

    if (GraphicsV3dFlushPending(backend)) {
        return OS_EBUSY;
    }
    status = __BeginUses(job);
    if (status == OS_EBUSY) {
        return OS_EBUSY;
    }
    if (status != OS_EOK) {
        __Stop(backend, status);
        return OS_ECANCELLED;
    }
    if (job->Addresses.Binning.End != 0) {
        return __StartBinning(backend, job, now);
    }
    return __StartRendering(backend, job, now);
}

void
GraphicsV3dQueueAdvance(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ uint32_t                   coreBits,
    _In_ uint64_t                   now)
{
    struct GraphicsV3dJob* job;
    oserr_t                status;

    while ((job = backend->QueueHead) != NULL && backend->State == GraphicsV3dDeviceRunning) {
        switch (job->Step) {
            case GraphicsV3dJobQueued:
                // Bits that came while no job ran belong to no job. This step
                // never reads them, and returns once the job has started.
                status = __StartJob(backend, job, now);
                if (status == OS_ECANCELLED) {
                    continue;
                }
                if (status == OS_EBUSY) {
                    return;
                }
                if (status != OS_EOK) {
                    GraphicsV3dResetStart(backend, OS_EDEVFAULT, "a register write failed");
                }
                return;

            case GraphicsV3dJobBinning:
                // The binner does not report BINNING_DONE while it waits for
                // memory, so OUT_OF_MEMORY comes first.
                if (coreBits & V3D_CORE_INT_OUT_OF_MEMORY) {
                    status = GraphicsV3dOverflowGive(backend, job);
                    if (status == OS_EOOM) {
                        // The binner waits for memory that never comes, and
                        // every later job waits behind it. Only a reset stops
                        // it, so it starts at once and ends the job with this
                        // error.
                        GraphicsV3dResetStart(backend, OS_EOOM,
                            "the binner needs more overflow chunks than there are");
                        return;
                    }
                    if (status != OS_EOK) {
                        GraphicsV3dResetStart(backend, OS_EDEVFAULT, "a register write failed");
                        return;
                    }
                }
                if (coreBits & V3D_CORE_INT_BINNING_DONE) {
                    status = __StartRendering(backend, job, now);
                    if (status != OS_EOK) {
                        GraphicsV3dResetStart(backend, OS_EDEVFAULT, "a register write failed");
                    }
                    return;
                }
                GraphicsV3dHangCheck(backend, job, now);
                return;

            case GraphicsV3dJobRendering:
                if (coreBits & V3D_CORE_INT_RENDER_DONE) {
                    // The next job, if any, starts at once. Its step reads no
                    // bits.
                    __Stop(backend, OS_EOK);
                    continue;
                }
                GraphicsV3dHangCheck(backend, job, now);
                return;

            default:
                // Only queued and running jobs are in the queue.
                ERROR("graphics-v3d-hardware: a job in step %u is in the queue", (uint32_t)job->Step);
                __Dequeue(backend);
                break;
        }
    }
}

void
GraphicsV3dQueueFailRunning(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ oserr_t                    result)
{
    struct GraphicsV3dJob* job = GraphicsV3dQueueRunning(backend);

    if (job != NULL) {
        __Fail(job, result);
    }
}

void
GraphicsV3dQueueStopRunning(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ oserr_t                    result)
{
    if (GraphicsV3dQueueRunning(backend) != NULL) {
        __Stop(backend, result);
    }
}

void
GraphicsV3dQueueFailQueued(
    _In_ struct GraphicsV3dBackend* backend)
{
    struct GraphicsV3dJob* previous;

    // A running job stays at the head: nothing proves that the GPU stopped
    // it, so its buffers stay protected. Only jobs behind it, and a head job
    // the GPU never saw, can end.
    while (backend->QueueHead != NULL && backend->QueueHead->Step == GraphicsV3dJobQueued) {
        __Stop(backend, OS_EDEVFAULT);
    }
    if (backend->QueueHead == NULL) {
        return;
    }
    previous = backend->QueueHead;
    while (previous->Next != NULL) {
        struct GraphicsV3dJob* job = previous->Next;

        previous->Next = job->Next;
        if (backend->QueueTail == job) {
            backend->QueueTail = previous;
        }
        job->Next = NULL;
        __Finish(backend, job, OS_EDEVFAULT);
    }
}

oserr_t
GraphicsV3dPrepareCommandList(
    _In_  void*                                device,
    _In_  const struct GraphicsJobResources*   resources,
    _In_  const struct GraphicsV3dHardwareJob* job,
    _Out_ void**                               preparedOut)
{
    struct GraphicsV3dBackend* backend = device;
    struct GraphicsV3dJob*     record = backend->FreeJobs;
    uint32_t                   i;
    uint32_t                   j;

    if (record == NULL) {
        // The pool holds one record for each job slot of each session.
        ERROR("graphics-v3d-hardware: no free job record");
        return OS_EBUSY;
    }
    if (resources->AccessCount > GRAPHICS_MAX_JOB_ACCESSES) {
        return OS_EINVALPARAMS;
    }

    // Each mapping gets one DMA use, however many accesses name it.
    record->UseCount = 0;
    for (i = 0; i < resources->AccessCount; i++) {
        struct GraphicsV3dMapping* mapping = resources->Accesses[i].BackendMapping;

        if (mapping == NULL) {
            // The extension names only mappings: the accesses of a list job,
            // or the mappings of a session job's lists and tile ranges.
            ERROR("graphics-v3d-hardware: a job names a buffer without a mapping");
            return OS_EINVALPARAMS;
        }
        for (j = 0; j < record->UseCount && record->Uses[j].Mapping != mapping; j++) {
        }
        if (j == record->UseCount) {
            record->Uses[record->UseCount].Mapping = mapping;
            record->Uses[record->UseCount].Use.Mapping = NULL;
            record->UseCount++;
        }
    }

    backend->FreeJobs = record->Next;
    backend->LiveJobs++;
    record->Next = NULL;
    record->Step = GraphicsV3dJobPrepared;
    record->Addresses = *job;
    record->Chunks = 0;
    record->Result = OS_EOK;
    record->EndFailures = 0;
    record->Faults = 0;
    *preparedOut = record;
    return OS_EOK;
}

static oserr_t
__Start(
    _In_    void* device,
    _InOut_ void* preparedJob)
{
    struct GraphicsV3dBackend* backend = device;
    struct GraphicsV3dJob*     job = preparedJob;

    if (job->Step != GraphicsV3dJobPrepared) {
        ERROR("graphics-v3d-hardware: start of a job in step %u", (uint32_t)job->Step);
        return OS_EINVALPARAMS;
    }

    // On a Failed device Advance ends the job at once with OS_EDEVFAULT. The
    // GPU never sees it.
    job->Step = GraphicsV3dJobQueued;
    if (backend->QueueTail == NULL) {
        backend->QueueHead = job;
    } else {
        backend->QueueTail->Next = job;
    }
    backend->QueueTail = job;
    GraphicsV3dAdvance(backend, GRAPHICS_V3D_TIME_UNKNOWN, GraphicsV3dPowerCycleNotAllowed);
    return OS_EOK;
}

static oserr_t
__Poll(
    _In_    void*    device,
    _InOut_ void*    preparedJob,
    _Out_   oserr_t* resultOut)
{
    struct GraphicsV3dBackend* backend = device;
    struct GraphicsV3dJob*     job = preparedJob;

    GraphicsV3dAdvance(backend, GRAPHICS_V3D_TIME_UNKNOWN, GraphicsV3dPowerCycleNotAllowed);
    if (job->Step == GraphicsV3dJobStopped && __EndUses(job) == OS_EOK) {
        job->Step = GraphicsV3dJobDone;
    }
    if (job->Step == GraphicsV3dJobDone) {
        *resultOut = job->Result;
        return OS_EOK;
    }
    if (backend->State == GraphicsV3dDeviceFailed && GraphicsV3dQueueRunning(backend) == job) {
        // The GPU was never proven to have stopped this job. An error that is
        // not OS_EINPROGRESS tells the core exactly that: the job keeps its
        // buffers and mappings.
        return OS_EDEVFAULT;
    }
    return OS_EINPROGRESS;
}

static void
__Destroy(
    _In_    void* device,
    _InOut_ void* preparedJob)
{
    struct GraphicsV3dBackend* backend = device;
    struct GraphicsV3dJob*     job = preparedJob;

    // The core destroys a job only before Start or after Poll answered
    // OS_EOK. A record in any other step may still be in the queue.
    if (job->Step != GraphicsV3dJobPrepared && job->Step != GraphicsV3dJobDone) {
        ERROR("graphics-v3d-hardware: destroy of a job in step %u, the record is kept", (uint32_t)job->Step);
        return;
    }
    job->Step = GraphicsV3dJobFree;
    job->Next = backend->FreeJobs;
    backend->FreeJobs = job;
    backend->LiveJobs--;
}

const struct GraphicsJobOps g_graphicsV3dJobs = {
    .Start = __Start,
    .Poll = __Poll,
    .Destroy = __Destroy
};
