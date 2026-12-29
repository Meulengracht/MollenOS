/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 *
 * V3D module: the record of the one GPU the module drives, and the functions
 * the files of the module share. Each file has one duty:
 * - platform.c: the variant of the device, its register blocks, the device
 *   stages, the DMA context, the hardware backend and the power cycle.
 *   V3dPlatformStart runs start steps 3 to 7 of
 *   docs/graphics-v3d-module-design.md (section 4.3), V3dPlatformStop undoes
 *   them.
 * - interrupt.c: the fast interrupt handler and its registration.
 * - service.c: the graphics core, the V3D extension and their protocols
 *   (step 8), and the worker step that hands interrupts and time to them.
 * - session_handle.c: the module's part of the session handles, which end a
 *   session when its client is gone.
 * - main.c: the module entry points, the driver contract, the interrupt
 *   event, the worker job and the locks.
 * platform.c, interrupt.c, service.c and session_handle.c hold every
 * decision. They call only DDK functions, the graphics libraries and the
 * session-handle library, so the host harness in testing/graphics builds
 * them unchanged. main.c holds what needs the module
 * runtime.
 *
 * Who calls what: every function here runs with the module lock held (see
 * main.c), except V3dFastInterrupt, which the kernel runs, and the calls of
 * V3dSessionHandleCalls, which the graphics core makes while it serves a
 * request.
 */

#ifndef __V3D_MODULE_DEVICE_H__
#define __V3D_MODULE_DEVICE_H__

#include <ddk/devices/platform.h>
#include <ddk/interrupts/interrupt.h>
#include <ddk/io.h>
#include <ddk/graphics/protocol.h>
#include <graphics/v3d_protocol.h>
#include <graphics/v3d_backend.h>
#include <os/osdefs.h>
#include <os/usched/mutex.h>
#include <ddk/session-handle/service.h>
#include <stdatomic.h>

// Position of each register block among the device resources. deviced lists
// the ranges of "reg" in order, and the binding of the node fixes the order
// of "reg-names": hub, core0, then sms on V3D 7.1.
#define V3D_RESOURCE_HUB  0U
#define V3D_RESOURCE_CORE 1U
#define V3D_RESOURCE_SMS  2U

// The smallest window each block must have: up to and including the last
// register the library or the interrupt handler uses in it.
#define V3D_HUB_WINDOW_BYTES  (V3D_MMU_DEBUG_INFO + sizeof(uint32_t))
#define V3D_CORE_WINDOW_BYTES (V3D_CORE_ERROR_STATUS + sizeof(uint32_t))
#define V3D_SMS_WINDOW_BYTES  (V3D_SMS_POWER_CONTROL + sizeof(uint32_t))

// Most interrupt lines a variant has: one on V3D 4.2, two on V3D 7.1.
#define V3D_INTERRUPT_MAX_LINES 2U

// Resources the fast handler gets on each line, by their index in the
// resource table of the line.
#define V3D_INTERRUPT_IO_HUB      0U
#define V3D_INTERRUPT_IO_CORE     1U
#define V3D_INTERRUPT_MEMORY_BITS 0U

// Period of the worker's timer step, in nanoseconds (design section 6.8).
#define V3D_TIMER_PERIOD_NS UINT64_C(10000000)

// Limits the module gives the graphics core and the hardware library
// (design section 6.9).
#define V3D_MAX_SESSIONS         8U
#define V3D_MAX_CONTEXTS         8U
#define V3D_MAX_BUFFERS          1024U
#define V3D_MAX_JOBS             16U
#define V3D_MAX_JOB_ACCESSES     64U
#define V3D_MAX_JOB_DEPENDENCIES 16U
#define V3D_MAX_BUFFER_BYTES     (UINT64_C(256) * 1024U * 1024U)
#define V3D_MAX_SESSION_BYTES    (UINT64_C(1024) * 1024U * 1024U)

/**
 * @brief The limits of each session (design section 6.9). The graphics core
 *        and the hardware library must get the same values, because the
 *        library sizes its pools from them.
 */
static inline struct GraphicsResourceLimits
V3dResourceLimits(void)
{
    struct GraphicsResourceLimits limits = {
        .MaxBuffers = V3D_MAX_BUFFERS,
        .MaxJobs = V3D_MAX_JOBS,
        .MaxBufferBytes = V3D_MAX_BUFFER_BYTES,
        .MaxSessionBytes = V3D_MAX_SESSION_BYTES,
        .MaxJobAccesses = V3D_MAX_JOB_ACCESSES,
        .MaxJobDependencies = V3D_MAX_JOB_DEPENDENCIES
    };

    return limits;
}

/**
 * How far V3dPlatformStart has come. Each value means that step and every
 * step before it are done. V3dPlatformStop undoes them from the last one
 * down, and goes back one value for each step it undoes.
 */
enum V3dStartStep {
    // Nothing is done, or everything is undone.
    V3dStartNone,
    // DevicePrepare: deviced powered the GPU and switched its clock on.
    V3dStartPrepared,
    // The hub block is mapped. It is the only block mapped before the
    // version check.
    V3dStartHubMapped,
    // The core0 block is mapped.
    V3dStartCoreMapped,
    // The sms block is mapped on V3D 7.1. On V3D 4.2 nothing was done.
    V3dStartSmsMapped,
    // The fast handler is installed on every interrupt line.
    V3dStartInterrupts,
    // The DMA context is open. deviced refuses DeviceStart for a driver
    // that holds no DMA context, so this step comes first.
    V3dStartDmaOpen,
    // DeviceStart: the GPU may do DMA.
    V3dStartStarted,
    // The hardware backend exists and brings the GPU up.
    V3dStartBackend
};

/**
 * How far V3dServiceStart has come, with the same rule as V3dStartStep.
 * V3dServiceStop does not undo them in the reverse order, see service.c.
 */
enum V3dServiceStep {
    // No graphics core exists.
    V3dServiceNone,
    // The graphics core exists.
    V3dServiceCoreCreated,
    // The V3D extension exists.
    V3dServiceExtensionCreated,
    // The common graphics protocol is attached to the module's server.
    V3dServiceCommonAttached,
    // The V3D protocol is attached too. Clients are served.
    V3dServiceV3dAttached
};

/**
 * Life of the device in the module.
 * Absent: No device was registered.
 * BringingUp: Start steps 3 to 7 are done. The hardware library brings the
 *             GPU up, and the worker waits until its state is Running or
 *             Failed.
 * Serving: The graphics core and the V3D extension serve clients through
 *          both protocols.
 * Stopped: The device is not used: there is no V3D (QEMU), a start step
 *          failed, bring-up failed, or the service could not be attached.
 *          StartStep and ServiceStep tell what is still held, because an undo
 *          step can fail. Unload tries to undo the rest.
 */
enum V3dDeviceStage {
    V3dDeviceAbsent,
    V3dDeviceBringingUp,
    V3dDeviceServing,
    V3dDeviceStopped
};

/**
 * Memory the fast handler shares with the module. The kernel maps it for the
 * handler, so it stays valid until every interrupt line is destroyed.
 * CoreBits, HubBits: V3D_INT_STATUS bits the handler acknowledged and the
 *                    module has not taken yet, one word for each block.
 * Failures: Register writes and event signals that failed in the handler.
 *           The handler cannot log, so the module reports the count.
 */
struct V3dInterruptShared {
    atomic_uint CoreBits;
    atomic_uint HubBits;
    atomic_uint Failures;
};

/**
 * The interrupt lines of the GPU.
 * Lines: One interrupt object for each line of the variant. Line i is entry
 *        i of the node's "interrupts" property.
 * Shared: The memory every line's handler writes to.
 */
struct V3dInterrupt {
    DeviceInterrupt_t         Lines[V3D_INTERRUPT_MAX_LINES];
    struct V3dInterruptShared Shared;
};

/**
 * The one GPU the module drives.
 * Platform: The device as deviced described it. Freed by main.c.
 * Variant: From the compatible string (V3dPlatformFindVariant).
 * EventDescriptor: The event the fast handler signals. main.c creates it
 *                  before V3dPlatformStart and closes it after
 *                  V3dPlatformStop has undone the interrupt step.
 * StartStep: How far the start steps have come.
 * Hub, Core, Sms: The register blocks. Sms is used on V3D 7.1 only.
 * Interrupt: The interrupt lines and their shared memory.
 * Dma: The DMA context. NULL while none is open.
 * Backend: The hardware backend. NULL while none exists.
 * Stage: Life of the device in the module.
 * ServiceStep: How far the service steps have come.
 * Server: The module's Gracht server, for both graphics protocols.
 * Authenticate: Reads the caller of a request (GraphicsAuthenticateVali on
 *               Vali, a host adapter in the tests).
 * Graphics, Extension: The graphics core and the V3D extension.
 * NextTimer: When the next timer step is due, on the monotonic clock in
 *            nanoseconds.
 * ProgressStatus: What the last progress call of the core returned. A
 *                 failure is logged only when it changes, because progress
 *                 runs every 10 ms.
 * ModuleLock: The module lock of main.c. The cleanup job of the session
 *             handles takes it to end a session.
 * SessionHandles: The handle service of the session handles
 *                 (session_handle/service.h).
 * CleanupJob: The cleanup job of the session handles, which the unload joins.
 *             UUID_INVALID (zero) while there is none.
 */
struct V3dDevice {
    PlatformDevice_t*                Platform;
    const struct GraphicsV3dVariant* Variant;
    int                              EventDescriptor;
    enum V3dStartStep                StartStep;
    DeviceIo_t                       Hub;
    DeviceIo_t                       Core;
    DeviceIo_t                       Sms;
    struct V3dInterrupt              Interrupt;
    struct DMAContext*               Dma;
    struct GraphicsV3dBackend*       Backend;
    enum V3dDeviceStage              Stage;
    enum V3dServiceStep              ServiceStep;
    gracht_server_t*                 Server;
    GraphicsAuthenticateFn           Authenticate;
    struct GraphicsService*          Graphics;
    struct GraphicsV3d*              Extension;
    uint64_t                         NextTimer;
    oserr_t                          ProgressStatus;
    struct usched_mtx*               ModuleLock;
    struct SessionHandleService      SessionHandles;
    uuid_t                           CleanupJob;
};

/////////////////////////////////////////////////////////////////////////////
// platform.c

/**
 * @brief Find the variant of a platform device. The compatibles are tried in
 *        firmware order, so the most specific one the hardware library knows
 *        decides.
 * @param platform A platform device that passed PlatformDeviceValidate.
 * @return The variant, or NULL when the library drives none of the
 *         compatibles (logged).
 */
__EXTERN const struct GraphicsV3dVariant*
V3dPlatformFindVariant(
    _In_ const PlatformDevice_t* platform);

/**
 * @brief Run start steps 3 to 7 of the design (section 4.3, with the order
 *        the hardware library asks for):
 *        1. DevicePrepare. deviced powers the GPU and starts its clock.
 *        2. Map the hub block, and only that block.
 *        3. Check the version in HUB_IDENT1. On a machine without a V3D
 *           (QEMU raspi4b) it reads 0. core0 is then never touched.
 *        4. Map core0, and sms on V3D 7.1.
 *        5. Install the fast handler on every interrupt line. The GPU's
 *           interrupts stay masked until the backend unmasks them.
 *        6. Open the DMA context with the address limit the MMU reports.
 *        7. DeviceStart. deviced answers OS_ECANCELLED when the driver holds
 *           no DMA context, so the context is opened first.
 *        8. Create the hardware backend. It starts bring-up.
 *        Each step logs its failure with its name. A failure undoes the steps
 *        before it in reverse order (V3dPlatformStop).
 * @param device A device with Platform, Variant and EventDescriptor set and
 *               StartStep at V3dStartNone.
 * @param now Current monotonic time in nanoseconds.
 * @return OS_EOK, OS_ENOTSUPPORTED when the GPU is not the one the variant
 *         expects, or the error of the step that failed.
 */
__EXTERN oserr_t
V3dPlatformStart(
    _In_ struct V3dDevice* device,
    _In_ uint64_t          now);

/**
 * @brief Undo the start steps, from the last one done down to DeviceStop.
 *        The graphics core must be destroyed first. An undo step that fails
 *        is logged and ends the call. StartStep then names that step, and a later
 *        call goes on from there.
 * @return OS_EOK when every step is undone, or the error of the step that
 *         failed.
 */
__EXTERN oserr_t
V3dPlatformStop(
    _In_ struct V3dDevice* device);

/**
 * @brief The power cycle function of the hardware library
 *        (GraphicsV3dPowerCycleFn): one DeviceReset. deviced releases the
 *        reset of the pm node and acquires it again. The DMA context, the
 *        interrupt lines and the stage of the device stay. The library calls
 *        it only from GraphicsV3dBackendTimer, while no job runs on the GPU.
 *        After a failure the device may stay held in reset, and deviced then
 *        accepts only another DeviceReset or DeviceStop (V3dPlatformStop).
 * @param context The device.
 * @return OS_EOK, or the error of DeviceReset (logged).
 */
__EXTERN oserr_t
V3dPlatformPowerCycle(
    _In_ void* context);

/////////////////////////////////////////////////////////////////////////////
// interrupt.c

/**
 * @brief The fast interrupt handler, the same on every line. It runs in the
 *        kernel's interrupt context. For core0 and then the hub it reads
 *        V3D_INT_STATUS, writes that value to V3D_INT_CLEAR, and adds it to
 *        the block's word in the shared memory. When it found any bit, it
 *        signals the event.
 * @param table Kernel functions for register access and the event signal.
 * @param context The resource table of the line.
 * @return IRQSTATUS_HANDLED when a bit was raised in either block, otherwise
 *         IRQSTATUS_NOT_HANDLED.
 */
__EXTERN irqstatus_t
V3dFastInterrupt(
    _In_ InterruptFunctionTable_t* table,
    _In_ void*                     context);

/**
 * @brief Install the fast handler on every interrupt line of the variant and
 *        enable delivery. Each line gets the hub and core0 blocks, the shared
 *        memory and the event descriptor. A failure destroys the lines again.
 * @param device The device, with hub and core0 mapped.
 * @return OS_EOK, or the error of the call that failed (logged).
 */
__EXTERN oserr_t
V3dInterruptRegister(
    _In_ struct V3dDevice* device);

/**
 * @brief Stop delivery and give every line back. Destroy waits for a running
 *        handler, so after OS_EOK nothing reads the registers or the shared
 *        memory any more. A line that is already destroyed is skipped.
 * @return OS_EOK, or the error of the first line that failed (logged).
 */
__EXTERN oserr_t
V3dInterruptDestroy(
    _In_ struct V3dDevice* device);

/**
 * @brief Take the bits the handler collected, and set both words back to 0.
 *        Bits the handler adds after this are kept for the next call. Also
 *        logs the failures the handler counted.
 * @param coreBitsOut Receives the core0 bits.
 * @param hubBitsOut Receives the hub bits.
 */
__EXTERN void
V3dInterruptTake(
    _In_  struct V3dDevice* device,
    _Out_ uint32_t*         coreBitsOut,
    _Out_ uint32_t*         hubBitsOut);

/////////////////////////////////////////////////////////////////////////////
// service.c

/**
 * @brief Move the device on by one worker step. main.c calls it when the
 *        fast handler signalled and when the timer step is due:
 *        1. Hand the collected interrupt bits to the hardware library.
 *        2. Let the graphics core make progress and answer waits.
 *        3. When the timer step is due (NextTimer), hand in the bits that
 *           came meanwhile and run the library's timer step, which may run
 *           the power cycle.
 *        4. While the device is BringingUp: once the library reports Running,
 *           start the handle service of the session handles
 *           (V3dSessionHandlesStart), then create and attach the service
 *           (V3dServiceStart). Once it reports Failed, or one of the two
 *           cannot be started, undo everything and stop the device. A handle
 *           service that runs then is only told to stop. The unload joins its
 *           job and closes it.
 *        Does nothing unless the device is BringingUp or Serving.
 * @param now Current monotonic time in nanoseconds.
 */
__EXTERN void
V3dDeviceStep(
    _In_ struct V3dDevice* device,
    _In_ uint64_t          now);

/**
 * @brief Create the graphics core and the V3D extension and attach both
 *        protocols to the module's server (step 8 of the design). The
 *        hardware library must report Running. A failure undoes what was
 *        done (V3dServiceStop).
 * @param now Current monotonic time in nanoseconds. It also makes the
 *            device generation of the core, see service.c.
 * @return OS_EOK, or the error of the step that failed (logged).
 */
__EXTERN oserr_t
V3dServiceStart(
    _In_ struct V3dDevice* device,
    _In_ uint64_t          now);

/**
 * @brief Detach both protocols, destroy the graphics core and free the
 *        extension. Destroying the core answers OS_EBUSY while accepted jobs
 *        have not ended. Call V3dDeviceStep and this function again until it
 *        succeeds.
 * @return OS_EOK when nothing of the service is left, OS_EBUSY while jobs
 *         remain, or another error of the core (logged).
 */
__EXTERN oserr_t
V3dServiceStop(
    _In_ struct V3dDevice* device);

/////////////////////////////////////////////////////////////////////////////
// session_handle.c

/**
 * @brief The session handle calls the module gives the graphics core (struct
 *        GraphicsSessionHandleOps), with device as their context. Create and
 *        Revoke are SessionHandleCreate and SessionHandleRevoke of
 *        session_handle/service.h. The core makes them while it serves a
 *        request, and they do not wait.
 */
__EXTERN struct GraphicsSessionHandleOps
V3dSessionHandleCalls(
    _In_ struct V3dDevice* device);

/**
 * @brief Start the handle service of the session handles
 *        (SessionHandleServiceStart) with ModuleLock as its lock. For each
 *        closed handle its cleanup job calls
 *        GraphicsProtocolSessionHandleClosed. Called by the worker step
 *        before V3dServiceStart. CleanupJob receives the job. main.c stops
 *        and closes SessionHandles itself.
 * @param device The device, with ModuleLock set.
 * @return OS_EOK, or the first error (logged), with nothing left behind.
 */
__EXTERN oserr_t
V3dSessionHandlesStart(
    _In_ struct V3dDevice* device);

#endif //!__V3D_MODULE_DEVICE_H__
