/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * Structures and functions shared by the files of the V3D hardware library.
 * Each file has one duty:
 * - variant.c: what differs between V3D 4.2 and 7.1, and the sms steps.
 * - mmu.c: page table entries, the MMU programming, the flush state machine
 *   and the fault report.
 * - address_space.c: the allocator of GPU addresses.
 * - memory.c: Bind and Unbind (GraphicsMemoryOps), and the creation of
 *   buffer storage through the device's DMA context.
 * - overflow.c: the overflow chunks of the binner.
 * - queue.c: the job record pool, the queue, the job steps and the job
 *   callbacks.
 * - reset.c: the hang check, the reset steps and the Failed state.
 * - backend.c: creation, teardown, the entry points of the module, Advance
 *   and the remaining callbacks.
 */
#ifndef __GRAPHICS_V3D_HARDWARE_PRIVATE_H__
#define __GRAPHICS_V3D_HARDWARE_PRIVATE_H__

#include <graphics/v3d_backend.h>
#include <os/types/handle.h>

// The longest any register wait may take: 100 ms, in nanoseconds. A wait that
// is still busy after this is a device fault.
#define GRAPHICS_V3D_REGISTER_WAIT_NS UINT64_C(100000000)
// Time between two looks of the hang check: 500 ms, in nanoseconds.
#define GRAPHICS_V3D_HANG_PERIOD_NS UINT64_C(500000000)
// A busy bit of the MMU flush is read this many times right away, after the
// write that started the step. The flush is usually done by then, so the
// common case finishes inside one call. After that the bit is read once on
// each Advance.
#define GRAPHICS_V3D_IMMEDIATE_POLLS 16U
// Failed resets in a row after which the device is Failed.
#define GRAPHICS_V3D_MAX_RESET_ATTEMPTS 3U
// Marks a call that brings no time, such as a callback of the core.
#define GRAPHICS_V3D_TIME_UNKNOWN UINT64_MAX

// The GPU address space: 4 GiB, one page table entry for each 4 KiB page.
#define GRAPHICS_V3D_ADDRESS_SPACE    UINT64_C(0x100000000)
#define GRAPHICS_V3D_PAGE_TABLE_PAGES (GRAPHICS_V3D_ADDRESS_SPACE / V3D_PAGE_SIZE)
#define GRAPHICS_V3D_PAGE_TABLE_BYTES (GRAPHICS_V3D_PAGE_TABLE_PAGES * sizeof(uint32_t))
// GPU addresses are handed out in granules of 128 KiB, the granule of the
// GPU's protection table. 32768 granules cover the 4 GiB.
#define GRAPHICS_V3D_GRANULE_BYTES    UINT64_C(0x20000)
#define GRAPHICS_V3D_GRANULES         ((uint32_t)(GRAPHICS_V3D_ADDRESS_SPACE / GRAPHICS_V3D_GRANULE_BYTES))
#define GRAPHICS_V3D_PAGES_PER_GRANULE ((uint32_t)(GRAPHICS_V3D_GRANULE_BYTES / V3D_PAGE_SIZE))
// The highest bus address a page table entry can hold.
#define GRAPHICS_V3D_BUS_LIMIT        ((UINT64_C(1) << 36) - 1)
// Bytes of all overflow chunks together.
#define GRAPHICS_V3D_OVERFLOW_BYTES \
    ((uint64_t)GRAPHICS_V3D_OVERFLOW_CHUNKS * GRAPHICS_V3D_OVERFLOW_CHUNK_BYTES)

/**
 * A deadline of a wait, on the caller's clock.
 * At: The time at which the wait has failed. Zero while the wait was started
 *     by a call without a time. The next call with a time sets it, so a wait
 *     never ends early.
 * Length: How long the wait may take, in nanoseconds.
 */
struct GraphicsV3dDeadline {
    uint64_t At;
    uint64_t Length;
};

/** Which calls may run the power cycle of a reset. */
enum GraphicsV3dPowerPolicy {
    // The callbacks of the core and the interrupt entry point.
    GraphicsV3dPowerCycleNotAllowed,
    // The timer entry point.
    GraphicsV3dPowerCycleAllowed
};

/**
 * Steps of an MMU flush. Each step is a register write followed by a wait for
 * a busy bit.
 * Idle: No flush runs.
 * Cache: The MMU cache flush was started. Waiting for FLUSHING to clear.
 * Tlb: The TLB clear was started. Waiting for TLB_CLEARING to clear.
 */
enum GraphicsV3dFlushStep {
    GraphicsV3dFlushIdle,
    GraphicsV3dFlushCache,
    GraphicsV3dFlushTlb
};

/**
 * The MMU flush state machine. Every change of the page table asks for a
 * flush by taking the next request number. A flush that starts covers every
 * request made before it started, so a request made while a flush runs gets
 * its own flush after that one.
 * Requested: The number of the newest request.
 * Started: The newest request the running flush covers.
 * Done: The newest request a finished flush covered. A request is done when
 *       its number is at most Done. No flush is pending when Done equals
 *       Requested.
 */
struct GraphicsV3dFlush {
    enum GraphicsV3dFlushStep  Step;
    uint64_t                   Requested;
    uint64_t                   Started;
    uint64_t                   Done;
    struct GraphicsV3dDeadline Deadline;
};

/**
 * Which GPU address granules are taken. One bit for each 128 KiB granule, set
 * when taken. Granule 0 is never handed out, because the GPU treats address
 * zero as special.
 */
struct GraphicsV3dAddressSpace {
    uint32_t Taken[GRAPHICS_V3D_GRANULES / 32U];
};

/**
 * Lifecycle of a mapping record.
 * Free: In the pool.
 * Bound: The buffer is entered in the page table.
 * Unbinding: The entries are cleared. The record waits for its flush and for
 *            DMAUnmap before it goes back to the pool.
 */
enum GraphicsV3dMappingState {
    GraphicsV3dMappingFree,
    GraphicsV3dMappingBound,
    GraphicsV3dMappingUnbinding
};

/**
 * One bound buffer.
 * Dma: The persistent DMA mapping of the buffer's SHM storage.
 * FirstGranule, GranuleCount: The GPU addresses it holds.
 * Pages: The number of page table entries it wrote, from the first page of
 *        FirstGranule on.
 * FlushTicket: The flush request Unbind waits for.
 * NextFree: Link of the pool's free list.
 */
struct GraphicsV3dMapping {
    enum GraphicsV3dMappingState State;
    struct DMAMapping*           Dma;
    uint32_t                     FirstGranule;
    uint32_t                     GranuleCount;
    uint32_t                     Pages;
    uint64_t                     FlushTicket;
    struct GraphicsV3dMapping*   NextFree;
};

/**
 * Steps of a job record.
 * Free: In the pool.
 * Prepared: Made by PrepareCommandList. Not started.
 * Queued: In the queue. The GPU has not seen it.
 * Binning: The binning executor runs its list.
 * Rendering: The render executor runs its list.
 * Stopped: The GPU has stopped, or never started, the job. Its DMA uses are
 *          being ended. It has left the queue.
 * Done: Every DMA use has ended. Result is final.
 */
enum GraphicsV3dJobStep {
    GraphicsV3dJobFree,
    GraphicsV3dJobPrepared,
    GraphicsV3dJobQueued,
    GraphicsV3dJobBinning,
    GraphicsV3dJobRendering,
    GraphicsV3dJobStopped,
    GraphicsV3dJobDone
};

/**
 * One mapping a job names, with the DMA use the job holds on it while the
 * GPU may touch it. Use.Mapping is NULL while no use is active.
 */
struct GraphicsV3dJobUse {
    struct GraphicsV3dMapping* Mapping;
    struct DMAUse              Use;
};

/**
 * The hang check of the running executor.
 * Next: When the next look is due.
 * Current, Return: The current and return address of the last look.
 * Readings: Number of looks since the executor started.
 */
struct GraphicsV3dHangCheck {
    struct GraphicsV3dDeadline Next;
    uint32_t                   Current;
    uint32_t                   Return;
    uint32_t                   Readings;
};

/**
 * One job.
 * Addresses: The register values, as the V3D extension checked them.
 * Uses, UseCount: Each mapping the job names, once.
 * Chunks: The overflow chunks the binner got for this job, one bit each.
 * Result: OS_EOK until something fails. The first failure is kept.
 * EndFailures: Failed DMAEndUse calls. The first one is logged.
 * Faults: MMU faults reported while the job ran. The first one is logged in
 *         full, the rest only as a count when the job ends.
 * Hang: The hang check of the running executor.
 * Next: Link of the queue, and of the pool's free list.
 */
struct GraphicsV3dJob {
    enum GraphicsV3dJobStep       Step;
    struct GraphicsV3dHardwareJob Addresses;
    struct GraphicsV3dJobUse      Uses[GRAPHICS_MAX_JOB_ACCESSES];
    uint32_t                      UseCount;
    uint64_t                      Chunks;
    oserr_t                       Result;
    uint32_t                      EndFailures;
    uint32_t                      Faults;
    struct GraphicsV3dHangCheck   Hang;
    struct GraphicsV3dJob*        Next;
};

/**
 * How far the overflow memory is set up. Creation goes forward through the
 * values and teardown goes back, so a failed teardown can be called again.
 * None: Nothing exists.
 * Created: The SHM buffer exists.
 * Mapped: The buffer is mapped for the device.
 * Entered: Its GPU addresses are taken and entered in the page table.
 * InUse: One DMA use is begun and kept for the life of the backend.
 */
enum GraphicsV3dOverflowStage {
    GraphicsV3dOverflowNone,
    GraphicsV3dOverflowCreated,
    GraphicsV3dOverflowMapped,
    GraphicsV3dOverflowEntered,
    GraphicsV3dOverflowInUse
};

/**
 * The overflow memory of the binner: GRAPHICS_V3D_OVERFLOW_CHUNKS chunks of
 * GRAPHICS_V3D_OVERFLOW_CHUNK_BYTES in one SHM buffer. Only the GPU uses it.
 * Shm, Dma, Use: The buffer, its persistent DMA mapping and the kept use.
 * FirstGranule: Its GPU addresses. Chunk i starts at FirstGranule * 128 KiB
 *               + i * GRAPHICS_V3D_OVERFLOW_CHUNK_BYTES.
 * Pages: Page table entries it wrote.
 * FreeChunks: One bit for each chunk, set while it is free.
 */
struct GraphicsV3dOverflow {
    enum GraphicsV3dOverflowStage Stage;
    OSHandle_t                    Shm;
    struct DMAMapping*            Dma;
    struct DMAUse                 Use;
    uint32_t                      FirstGranule;
    uint32_t                      Pages;
    uint64_t                      FreeChunks;
};

/**
 * Steps of a reset. Bring-up enters at PowerUpRequest (V3D 7.1) or Program
 * (V3D 4.2), because the module has just powered the GPU.
 * IsolateRequest, IsolateWait: V3D 7.1 only. Ask the sms block to isolate the
 *                              GPU, and wait until it has.
 * PowerCycle: Wait for the timer entry point, then call the power cycle
 *             function.
 * PowerUpRequest, PowerUpWait: V3D 7.1 only. Clear the power off state of
 *                              the sms block, and wait until it is idle.
 * Program: Write the fixed registers, the MMU and the interrupt masks.
 * FlushWait: Wait for the MMU flush that the programming asked for.
 */
enum GraphicsV3dResetStep {
    GraphicsV3dResetIsolateRequest,
    GraphicsV3dResetIsolateWait,
    GraphicsV3dResetPowerCycle,
    GraphicsV3dResetPowerUpRequest,
    GraphicsV3dResetPowerUpWait,
    GraphicsV3dResetProgram,
    GraphicsV3dResetFlushWait
};

/**
 * The reset state machine.
 * Step: The current step, while the device is Resetting.
 * Deadline: The deadline of the current wait.
 * FailedAttempts: Failed resets in a row.
 * JobResult: The result of the job that ran when the reset started.
 */
struct GraphicsV3dReset {
    enum GraphicsV3dResetStep  Step;
    struct GraphicsV3dDeadline Deadline;
    uint32_t                   FailedAttempts;
    oserr_t                    JobResult;
};

/**
 * How far teardown has come. A failed DMA or SHM call stops it, and the next
 * call goes on from there.
 */
enum GraphicsV3dTeardownStep {
    GraphicsV3dTeardownNone,
    GraphicsV3dTeardownOverflow,
    GraphicsV3dTeardownScratch,
    GraphicsV3dTeardownPageTable
};

/**
 * The backend of one GPU.
 * State: See enum GraphicsV3dDeviceState.
 * Variant, Hub, Core, Sms, Dma: From the setup.
 * PowerCycle, PowerContext: From the setup.
 * Identity: The identity registers, read when the GPU is programmed. All
 *           zero until the first programming: a GPU that passed the version
 *           check never reports zero in HubIdent1.
 * FaultShift: Left shift of V3D_MMU_FAULT_ADDRESS that gives the GPU address.
 * PageTable, Entries, PageTableAddress: The page table, its CPU view and its
 *                                       bus address.
 * Scratch, ScratchAddress: The page faulting accesses go to.
 * Addresses: The GPU address allocator.
 * Flush: The MMU flush state machine.
 * Overflow: The overflow chunks.
 * Reset: The reset state machine.
 * PendingCore, PendingHub: Interrupt bits handed in and not handled yet.
 * Jobs, JobCount, FreeJobs, LiveJobs: The job record pool.
 * QueueHead, QueueTail: The job queue, in start order. The head is the job
 *                       the GPU runs or will run next.
 * Mappings, MappingCount, FreeMappings, LiveMappings: The mapping pool.
 * Storage: The storage callbacks the core gets. They are those of the SHM
 *          storage library, with a Create that creates the storage through
 *          Dma, and they state that client views need no CPU access calls.
 *          See GraphicsV3dStorageSetUp.
 * Forms: The job forms the backend offers. GraphicsV3dStorageSetUp sets it
 *        together with Storage, because session jobs are safe only on that
 *        storage. GraphicsV3dBackendHardware reports it.
 * Teardown: How far teardown has come.
 */
struct GraphicsV3dBackend {
    enum GraphicsV3dDeviceState      State;
    const struct GraphicsV3dVariant* Variant;
    DeviceIo_t*                      Hub;
    DeviceIo_t*                      Core;
    DeviceIo_t*                      Sms;
    struct DMAContext*               Dma;
    GraphicsV3dPowerCycleFn          PowerCycle;
    void*                            PowerContext;
    struct GraphicsV3dIdentity       Identity;
    uint32_t                         FaultShift;
    struct DMABuffer*                PageTable;
    uint32_t*                        Entries;
    uint64_t                         PageTableAddress;
    struct DMABuffer*                Scratch;
    uint64_t                         ScratchAddress;
    struct GraphicsV3dAddressSpace   Addresses;
    struct GraphicsV3dFlush          Flush;
    struct GraphicsV3dOverflow       Overflow;
    struct GraphicsV3dReset          Reset;
    uint32_t                         PendingCore;
    uint32_t                         PendingHub;
    struct GraphicsV3dJob*           Jobs;
    uint32_t                         JobCount;
    struct GraphicsV3dJob*           FreeJobs;
    uint32_t                         LiveJobs;
    struct GraphicsV3dJob*           QueueHead;
    struct GraphicsV3dJob*           QueueTail;
    struct GraphicsV3dMapping*       Mappings;
    uint32_t                         MappingCount;
    struct GraphicsV3dMapping*       FreeMappings;
    uint32_t                         LiveMappings;
    struct GraphicsStorageOps        Storage;
    enum GraphicsV3dJobForms         Forms;
    enum GraphicsV3dTeardownStep     Teardown;
};

// backend.c

/**
 * @brief Write one register and log a failure.
 * @param backend The backend, for the log.
 * @param block The register block.
 * @param offset Offset of the register in the block.
 * @param value The value.
 * @return OS_EOK, or the error of DeviceIoWrite.
 */
oserr_t
GraphicsV3dWrite(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ DeviceIo_t*                block,
    _In_ size_t                     offset,
    _In_ uint32_t                   value);

/**
 * @brief Read one register. DeviceIoRead logs a read that fails and returns 0.
 */
uint32_t
GraphicsV3dRead(
    _In_ DeviceIo_t* block,
    _In_ size_t      offset);

/** @brief Start a wait of length nanoseconds at now (which may be unknown). */
void
GraphicsV3dDeadlineStart(
    _Out_ struct GraphicsV3dDeadline* deadline,
    _In_  uint64_t                    length,
    _In_  uint64_t                    now);

/**
 * @brief Tell whether a wait has run out. A call without a time never says
 *        yes, and the first call with a time sets a deadline that was
 *        started without one.
 */
bool
GraphicsV3dDeadlinePassed(
    _InOut_ struct GraphicsV3dDeadline* deadline,
    _In_    uint64_t                    now);

/**
 * @brief Read the identity registers. Runs when the GPU is powered and
 *        programmed, because on V3D 7.1 core0 must not be read before the
 *        sms block has left its power off state.
 */
void
GraphicsV3dReadIdentity(
    _In_ struct GraphicsV3dBackend* backend);

/**
 * @brief Move every state machine forward: the reset steps, the interrupt
 *        bits handed in, the MMU flush and the job queue.
 * @param backend The backend.
 * @param now Current time, or GRAPHICS_V3D_TIME_UNKNOWN.
 * @param policy Whether this call may run the power cycle of a reset.
 */
void
GraphicsV3dAdvance(
    _In_ struct GraphicsV3dBackend*  backend,
    _In_ uint64_t                    now,
    _In_ enum GraphicsV3dPowerPolicy policy);

// variant.c

/** @brief Ask the sms block to isolate the GPU for a reset. */
oserr_t
GraphicsV3dSmsRequestReset(
    _In_ struct GraphicsV3dBackend* backend);

/** @brief Tell whether the sms block has finished isolating the GPU. */
bool
GraphicsV3dSmsResetDone(
    _In_ struct GraphicsV3dBackend* backend);

/** @brief Ask the sms block to clear its power off state. */
oserr_t
GraphicsV3dSmsRequestPowerUp(
    _In_ struct GraphicsV3dBackend* backend);

/** @brief Tell whether the sms block reports idle after a power up. */
bool
GraphicsV3dSmsPoweredUp(
    _In_ struct GraphicsV3dBackend* backend);

// address_space.c

/**
 * @brief Take the first run of free granules that is long enough.
 * @param space The allocator.
 * @param count Number of granules.
 * @param firstOut Receives the first granule of the run.
 * @return OS_EOK, or OS_EOOM when no run is long enough. A count of zero
 *         gives OS_EOOM too.
 */
oserr_t
GraphicsV3dAddressTake(
    _InOut_ struct GraphicsV3dAddressSpace* space,
    _In_    uint32_t                        count,
    _Out_   uint32_t*                       firstOut);

/** @brief Give back a run that GraphicsV3dAddressTake handed out. */
void
GraphicsV3dAddressFree(
    _InOut_ struct GraphicsV3dAddressSpace* space,
    _In_    uint32_t                        first,
    _In_    uint32_t                        count);

// mmu.c

/**
 * @brief Enter the pages of a DMA segment list into the page table, valid and
 *        writable, from the first page of a granule on.
 * @param backend The backend.
 * @param firstGranule The granule of the first page.
 * @param segments The segment list, in buffer order.
 * @param segmentCount Number of segments.
 * @param bytes Bytes the segments must cover together, whole pages.
 * @return OS_EOK, or OS_EINVALPARAMS when a segment is not whole pages, lies
 *         past what an entry can hold, or the segments do not cover bytes.
 *         On failure no entry stays written.
 */
oserr_t
GraphicsV3dMmuEnter(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ uint32_t                   firstGranule,
    _In_ const struct DMASegment*   segments,
    _In_ uint32_t                   segmentCount,
    _In_ uint64_t                   bytes);

/** @brief Clear pages page table entries from the first page of a granule on. */
void
GraphicsV3dMmuClear(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ uint32_t                   firstGranule,
    _In_ uint32_t                   pages);

/**
 * @brief Write the fixed registers, the MMU and the interrupt masks, after a
 *        power on, and ask for the MMU flush that must follow.
 * @return OS_EOK, or the error of the first write that failed.
 */
oserr_t
GraphicsV3dMmuProgram(
    _In_ struct GraphicsV3dBackend* backend);

/** @brief Ask for an MMU flush. @return The request number. */
uint64_t
GraphicsV3dFlushRequest(
    _In_ struct GraphicsV3dBackend* backend);

/** @brief Tell whether the flush of a request number has finished. */
bool
GraphicsV3dFlushDone(
    _In_ const struct GraphicsV3dBackend* backend,
    _In_ uint64_t                         ticket);

/** @brief Tell whether any requested flush has not finished. */
bool
GraphicsV3dFlushPending(
    _In_ const struct GraphicsV3dBackend* backend);

/**
 * @brief Move the flush state machine forward. Runs only while the GPU is
 *        programmed.
 * @return OS_EOK when the flush is done or still waits, OS_ETIMEOUT when a
 *         busy bit missed its deadline, or the error of a register write.
 */
oserr_t
GraphicsV3dFlushAdvance(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ uint64_t                   now);

/**
 * @brief Report an MMU fault: read the fault state, log it, and clear it.
 *        A fault of a running job is logged in full only when it is the
 *        job's first. The job counts every fault.
 * @param job The running job, or NULL when no job runs.
 * @return OS_EOK, or the error of the register write that clears the fault.
 */
oserr_t
GraphicsV3dMmuReportFault(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ struct GraphicsV3dJob*     job);

// overflow.c

/** @brief Create, map, enter and begin using the overflow memory. */
oserr_t
GraphicsV3dOverflowCreate(
    _In_ struct GraphicsV3dBackend* backend);

/** @brief Undo GraphicsV3dOverflowCreate, from where it got to. */
oserr_t
GraphicsV3dOverflowDestroy(
    _In_ struct GraphicsV3dBackend* backend);

/**
 * @brief Hand the binner the next free chunk for a job.
 * @return OS_EOK, OS_EOOM when no chunk is free, or the error of a register
 *         write.
 */
oserr_t
GraphicsV3dOverflowGive(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ struct GraphicsV3dJob*     job);

/** @brief Give back the chunks of a job that the GPU no longer runs. */
void
GraphicsV3dOverflowReturn(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ struct GraphicsV3dJob*     job);

// queue.c

/** @brief Allocate the job record pool. */
oserr_t
GraphicsV3dQueueCreate(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ uint32_t                   jobCount);

/**
 * @brief Move the job at the head of the queue forward while the GPU runs.
 * @param coreBits The core interrupt bits handed in since the last call.
 */
void
GraphicsV3dQueueAdvance(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ uint32_t                   coreBits,
    _In_ uint64_t                   now);

/** @brief The job the GPU runs, or NULL. */
struct GraphicsV3dJob*
GraphicsV3dQueueRunning(
    _In_ struct GraphicsV3dBackend* backend);

/**
 * @brief Record a failure on the running job, if one runs. The job goes on,
 *        and ends with the error once the GPU has stopped it.
 */
void
GraphicsV3dQueueFailRunning(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ oserr_t                    result);

/**
 * @brief End the running job after a power cycle stopped the GPU. Its result
 *        is its own failure, or result when it had none.
 */
void
GraphicsV3dQueueStopRunning(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ oserr_t                    result);

/**
 * @brief End every queued job that has not started with OS_EDEVFAULT. Advance
 *        runs it on each call while the device is Failed.
 */
void
GraphicsV3dQueueFailQueued(
    _In_ struct GraphicsV3dBackend* backend);

extern const struct GraphicsJobOps g_graphicsV3dJobs;

/** @brief The PrepareCommandList callback of the V3D hardware interface. */
oserr_t
GraphicsV3dPrepareCommandList(
    _In_  void*                                device,
    _In_  const struct GraphicsJobResources*   resources,
    _In_  const struct GraphicsV3dHardwareJob* job,
    _Out_ void**                               preparedOut);

// memory.c

/** @brief Allocate the mapping record pool. */
oserr_t
GraphicsV3dMemoryCreate(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ uint32_t                   mappingCount);

extern const struct GraphicsMemoryOps g_graphicsV3dMemory;

/**
 * @brief Fill in backend->Storage: the callbacks of the SHM storage library,
 *        with a Create that creates each buffer through the backend's DMA
 *        context (GraphicsShmDeviceStorageCreate). The kernel then gives the
 *        storage the CPU cache policy of the GPU. Also sets backend->Forms
 *        to both job forms, and backend->Storage.ClientViewAccessCalls to
 *        NotNeeded, both of which that storage makes safe (see memory.c).
 *        Runs once, at creation, before the core and the extension can see
 *        either.
 */
void
GraphicsV3dStorageSetUp(
    _In_ struct GraphicsV3dBackend* backend);

// reset.c

/**
 * @brief Start a reset after a device fault. Nothing touches the GPU from
 *        here on until the reset steps reprogram it.
 * @param backend The backend, in state Running. Every caller runs only then.
 * @param jobResult The result of the job that runs, unless it failed already.
 * @param reason What went wrong, for the log.
 */
void
GraphicsV3dResetStart(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ oserr_t                    jobResult,
    _In_ const char*                reason);

/** @brief Put the device in Resetting at the first bring-up step. */
void
GraphicsV3dResetBringUp(
    _In_ struct GraphicsV3dBackend* backend);

/** @brief Move the reset steps forward while the device is Resetting. */
void
GraphicsV3dResetAdvance(
    _In_ struct GraphicsV3dBackend*  backend,
    _In_ uint64_t                    now,
    _In_ enum GraphicsV3dPowerPolicy policy);

/**
 * @brief Look at the running executor when the hang check is due, and start
 *        a reset when it has not moved since the last look.
 */
void
GraphicsV3dHangCheck(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ struct GraphicsV3dJob*     job,
    _In_ uint64_t                   now);

/** @brief Start the hang check of an executor that was just started. */
void
GraphicsV3dHangStart(
    _In_ struct GraphicsV3dJob* job,
    _In_ uint64_t               now);

#endif //!__GRAPHICS_V3D_HARDWARE_PRIVATE_H__
