/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The hardware backend of the V3D GPU of the Raspberry Pi 4 (V3D 4.2) and 5
 * (V3D 7.1): the library graphics-v3d-hardware.
 *
 * The library programs the GPU. It reaches the hardware only through DDK
 * calls: DeviceIoRead and DeviceIoWrite on the register blocks the module
 * mapped, and the DMA calls on the DMA context the module opened. It never
 * maps registers, opens interrupts, changes the device stage or sleeps. Those
 * belong to the module. Everything that takes time is a step of a state
 * machine, and the module's calls move the steps forward.
 *
 * Who may call what, and from where:
 *
 * | Entry point                     | Caller                                  |
 * | ---                             | ---                                     |
 * | GraphicsV3dVariantFind          | The module, when it gets the device.    |
 * | GraphicsV3dBackendCheckVersion  | The module, after it mapped hub only.   |
 * | GraphicsV3dBackendAddressLimit  | The module, before DMAOpen.             |
 * | GraphicsV3dBackendCreate        | The module, once, at its start.         |
 * | GraphicsV3dBackendInterrupt     | The module's worker job.                |
 * | GraphicsV3dBackendTimer         | The module's timer job, and only there. |
 * | GraphicsV3dBackendState         | The module, at any time.                |
 * | GraphicsV3dBackendDestroy       | The module, after the core is destroyed.|
 * | The callback tables             | The graphics core and the V3D extension.|
 *
 * All of them run on the module's one serialized executor, the same one the
 * graphics core runs on. None of them may run at the same time as another.
 *
 * Only GraphicsV3dBackendTimer can call the power cycle function the module
 * gives at creation. The callbacks of the graphics core can therefore never
 * end up in DeviceStop or DevicePrepare, which talk to deviced and may take
 * time.
 *
 * Time: every entry point that can start or check a wait takes now, the
 * current monotonic time in nanoseconds. It is the same clock and the same
 * value the module passes to GraphicsProtocolProgress. The callbacks of the
 * core get no time. A wait that starts inside one of them gets its deadline
 * at the next entry point that brings a time, so a wait never ends early.
 */
#ifndef __GRAPHICS_V3D_BACKEND_H__
#define __GRAPHICS_V3D_BACKEND_H__

#include <ddk/graphics/backend.h>
#include <graphics/v3d_hardware.h>
#include <graphics/v3d_registers.h>
#include <ddk/dma/dma.h>
#include <ddk/io.h>

// Most sessions, and most job slots for each session, the library sizes its
// pools for. The core allows more, the hardware backend does not need more.
#define GRAPHICS_V3D_BACKEND_MAX_SESSIONS 8U
#define GRAPHICS_V3D_BACKEND_MAX_JOBS     16U
// Number of overflow chunks for the binner, and the size of each one. The
// chunks are mapped at bring-up and take this much of the GPU address space.
#define GRAPHICS_V3D_OVERFLOW_CHUNKS      64U
#define GRAPHICS_V3D_OVERFLOW_CHUNK_BYTES (256U * 1024U)

/**
 * Whether the GPU has the sms block and its power and reset steps.
 * None: No sms block (V3D 4.2).
 * Present: An sms block (V3D 7.1). The library clears its power off state at
 *          bring-up and after each power cycle, and asks it to isolate the
 *          GPU before each power cycle.
 */
enum GraphicsV3dSmsBlock {
    GraphicsV3dSmsNone,
    GraphicsV3dSmsPresent
};

/**
 * What differs between the GPUs this library drives. The register sequences
 * are the same on both for everything the library does.
 * Compatible: The compatible string of the device tree node.
 * Name: A name for log messages.
 * Version: The version HUB_IDENTITY1 must report, major * 10 + minor.
 * Sms: Whether the sms block exists. When it does, the module maps it and
 *      gives it at creation.
 * InterruptLines: Number of interrupt lines of the node. 1 means one line for
 *                 the hub and the core. 2 means the hub line first and then
 *                 the core line.
 */
struct GraphicsV3dVariant {
    const char*              Compatible;
    const char*              Name;
    uint32_t                 Version;
    enum GraphicsV3dSmsBlock Sms;
    uint32_t                 InterruptLines;
};

/**
 * State of the device.
 * Stopped: Before bring-up has started, and after teardown. Nothing touches
 *          the GPU.
 * Running: The GPU is programmed. Jobs run.
 * Resetting: The GPU is being brought to a known state, at bring-up or after
 *            a fault. Start still queues jobs, and Bind and Unbind still
 *            write the page table, but nothing else touches the GPU until the
 *            steps are done.
 * Failed: Three resets (or bring-up attempts) in a row failed. Every queued
 *         and every later job ends with an error. Nothing touches the GPU
 *         any more. Nothing proves that the GPU stopped, so the job that ran
 *         keeps its buffers (Poll answers OS_EDEVFAULT), and no MMU flush
 *         runs any more. Unbind therefore answers OS_EBUSY for ever and the
 *         storage of its buffer stays: the GPU could still reach the pages
 *         through an old TLB entry.
 */
enum GraphicsV3dDeviceState {
    GraphicsV3dDeviceStopped,
    GraphicsV3dDeviceRunning,
    GraphicsV3dDeviceResetting,
    GraphicsV3dDeviceFailed
};

/**
 * @brief Switch the power of the GPU off and on again. The module implements
 *        it, for example with DeviceStop followed by DevicePrepare. It may
 *        take time. The library calls it only from GraphicsV3dBackendTimer.
 * @param context The PowerContext given at creation.
 * @return OS_EOK when the GPU was powered off and is powered again, or an
 *         error. An error counts as a failed reset.
 */
typedef oserr_t (*GraphicsV3dPowerCycleFn)(
    _In_ void* context);

/**
 * Everything GraphicsV3dBackendCreate needs. The library keeps the pointers.
 * Variant: From GraphicsV3dVariantFind.
 * Hub, Core: The mapped hub and core0 register blocks.
 * Sms: The mapped sms block when the variant has one, NULL otherwise.
 * Dma: The DMA context of the device, open for the life of the backend.
 * MaxSessions: The MaxSessions the module gives the core. At most
 *              GRAPHICS_V3D_BACKEND_MAX_SESSIONS.
 * Limits: The resource limits the module gives the core. MaxJobs is at most
 *         GRAPHICS_V3D_BACKEND_MAX_JOBS. The library sizes its pools of job
 *         records and mapping records from these, so no callback allocates.
 * PowerCycle, PowerContext: The power cycle function and its argument.
 */
struct GraphicsV3dBackendSetup {
    const struct GraphicsV3dVariant* Variant;
    DeviceIo_t*                      Hub;
    DeviceIo_t*                      Core;
    DeviceIo_t*                      Sms;
    struct DMAContext*               Dma;
    uint32_t                         MaxSessions;
    struct GraphicsResourceLimits    Limits;
    GraphicsV3dPowerCycleFn          PowerCycle;
    void*                            PowerContext;
};

struct GraphicsV3dBackend;

/**
 * @brief Find the variant of a device tree node by its compatible string.
 * @param compatible The compatible string, for example "brcm,2711-v3d".
 * @return The variant, or NULL when the library does not drive that GPU.
 */
const struct GraphicsV3dVariant*
GraphicsV3dVariantFind(
    _In_ const char* compatible);

/**
 * @brief Check that the GPU behind the hub block is the one the variant
 *        expects. Reads HUB_IDENTITY1 and nothing else. The module calls it
 *        before it maps core0: on a machine without a V3D (QEMU), the hub
 *        reads zero and core0 must never be touched.
 * @param variant The variant of the node.
 * @param hub The mapped hub block.
 * @return OS_EOK, or OS_ENOTSUPPORTED for another version (logged).
 */
oserr_t
GraphicsV3dBackendCheckVersion(
    _In_ const struct GraphicsV3dVariant* variant,
    _In_ DeviceIo_t*                      hub);

/**
 * @brief Return the highest bus address the GPU can reach, for DMAOpen. It is
 *        the bus width the MMU reports, and never more than a page table
 *        entry can hold (2^36 - 1).
 * @param hub The mapped hub block of a GPU that passed the version check.
 * @return The highest reachable bus address (inclusive).
 */
uint64_t
GraphicsV3dBackendAddressLimit(
    _In_ DeviceIo_t* hub);

/**
 * @brief Create the backend and start bring-up.
 * The flow is:
 * 1. Check the setup and the version (GraphicsV3dBackendCheckVersion).
 * 2. Allocate the pools, the page table (4 MiB, one block), the scratch page
 *    and the overflow chunks (one SHM buffer, mapped for the device, entered
 *    into the page table, with one DMA use begun and kept).
 * 3. Start the bring-up steps: on V3D 7.1 clear the sms power off state and
 *    wait for idle. Then read the identity registers for ReadIdentity,
 *    program the fixed registers, the MMU and the interrupt masks, and flush
 *    the MMU. Core0 is not touched before the sms block is idle.
 * The module has powered the GPU (DevicePrepare) and started the device
 * before this call. The backend is in state Resetting until the bring-up
 * steps are done. Call GraphicsV3dBackendTimer until the state is Running or
 * Failed, before the module creates the graphics core. A failed bring-up
 * attempt is handled like a failed reset: the next attempt is a full reset
 * with a power cycle, and after three failures in a row the state is Failed.
 * @param setup The setup. Read during the call, its pointers are kept.
 * @param now Current monotonic time in nanoseconds.
 * @param backendOut Receives the backend. Unchanged on failure.
 * @return OS_EOK, OS_EINVALPARAMS for a bad setup, OS_ENOTSUPPORTED for a GPU
 *         of another version, OS_EOOM, or the error of a DMA or SHM call.
 *         Every failure is logged, and undoes what was done before it.
 */
oserr_t
GraphicsV3dBackendCreate(
    _In_  const struct GraphicsV3dBackendSetup* setup,
    _In_  uint64_t                              now,
    _Out_ struct GraphicsV3dBackend**           backendOut);

/**
 * @brief Tear the backend down and free it. Call it after the graphics core
 *        and the V3D extension are destroyed. It masks the GPU interrupts
 *        when the GPU is running, then gives back the overflow chunks, the
 *        scratch page and the page table. The module powers the GPU off
 *        afterwards.
 * @param backend The backend.
 * @return OS_EOK when the backend is freed. OS_EBUSY while a job record or a
 *         mapping is still in use, and nothing changes. Any other error is
 *         that of a DMA or SHM call (logged): the backend stays, nothing
 *         touches the GPU any more, and a later call goes on where this one
 *         stopped.
 */
oserr_t
GraphicsV3dBackendDestroy(
    _In_ struct GraphicsV3dBackend* backend);

/**
 * @brief Hand the library the interrupt bits the handler collected, and move
 *        every state machine forward. Call it from the module's worker job,
 *        which the event wakes, with the two words taken from the shared
 *        memory (and then cleared there). Also call it with what has been collected right
 *        before each call of GraphicsV3dBackendTimer, so that no bit from
 *        before a reset reaches the library after it.
 * @param backend The backend.
 * @param coreBits The collected V3D_INT_STATUS bits of core0.
 * @param hubBits The collected V3D_INT_STATUS bits of the hub.
 * @param now Current monotonic time in nanoseconds.
 */
void
GraphicsV3dBackendInterrupt(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ uint32_t                   coreBits,
    _In_ uint32_t                   hubBits,
    _In_ uint64_t                   now);

/**
 * @brief The timer step. Moves every state machine forward, checks deadlines
 *        and the hang check, and runs the power cycle of a reset when one is
 *        due. Call it only from the module's timer job, every 10 ms, after
 *        GraphicsProtocolProgress. It is the only entry point that may call
 *        the power cycle function, which may take time.
 * @param backend The backend.
 * @param now Current monotonic time in nanoseconds.
 */
void
GraphicsV3dBackendTimer(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ uint64_t                   now);

/**
 * @brief Return the state of the device.
 * @param backend The backend.
 * @return The state.
 */
enum GraphicsV3dDeviceState
GraphicsV3dBackendState(
    _In_ const struct GraphicsV3dBackend* backend);

/**
 * @brief Return the callback tables for GraphicsServiceCreate: trivial
 *        contexts, the SHM storage of graphics-shm created through the
 *        GPU's DMA context (GraphicsShmDeviceStorageCreate), the job
 *        callbacks and the GPU memory callbacks, with the backend as their
 *        device. Give the core the MaxSessions and Limits of the setup,
 *        with MaxJobAccesses at least 6, as the V3D extension asks.
 * @param backend The backend.
 * @return The tables.
 */
struct GraphicsBackend
GraphicsV3dBackendCallbacks(
    _In_ struct GraphicsV3dBackend* backend);

/**
 * @brief Return the hardware interface for GraphicsV3dCreate: ReadIdentity,
 *        PrepareCommandList, the backend as device, and the job forms.
 *        ReadIdentity answers OS_EBUSY until bring-up has read the identity,
 *        so create the extension once the state is Running. Both variants
 *        offer list jobs and session jobs. A session job names no buffers,
 *        so no device use does cache work for most of what it reaches. That
 *        is safe because the storage from GraphicsV3dBackendCallbacks comes
 *        from the GPU's DMA context, whose CPU mappings are uncached where
 *        the GPU does not see the CPU cache. The forms and the storage are
 *        set in one place (memory.c), so they cannot disagree.
 * @param backend The backend.
 * @return The hardware interface.
 */
struct GraphicsV3dHardware
GraphicsV3dBackendHardware(
    _In_ struct GraphicsV3dBackend* backend);

#endif //!__GRAPHICS_V3D_BACKEND_H__
