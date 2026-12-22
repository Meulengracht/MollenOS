/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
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
 * bcm-display module: state records and internal interfaces shared across
 * storage.c, interrupt.c, platform.c, service.c, render.c, render_wait.c and
 * main.c.
 *
 * Locking: every function declared here runs under the module lock in main.c,
 * except BcmDisplayPvFastInterrupt, which runs in the kernel interrupt context,
 * and the functions of render.c and render_wait.c, which say which lock they
 * take.
 */

#ifndef __BCM_DISPLAY_MODULE_DEVICE_H__
#define __BCM_DISPLAY_MODULE_DEVICE_H__

#include <bcm_display/hardware.h>
#include <ddk/devices/platform.h>
#include <ddk/dma.h>
#include <ddk/graphics/progress-record.h>
#include <ddk/interrupts/interrupt.h>
#include <ddk/io.h>
#include <display/protocol.h>
#include <os/osdefs.h>
#include <os/types/grants.h>
#include <os/types/handle.h>
#include <os/usched/cond.h>
#include <os/usched/mutex.h>
#include <session_handle/service.h>
#include <stdatomic.h>

#include "record_futex.h"

// Firmware device nodes assigned to this driver. All three must be registered
// before hardware bring-up starts.
enum BcmDisplayNodeSlot {
    BcmDisplayNodeHvs = 0,
    BcmDisplayNodePixelValve = 1,
    BcmDisplayNodeHdmi0 = 2,
    BcmDisplayNodeCount = 3
};

// HDMI0 device tree register indices mapped by platform.c.
// Indices 5 (metadata), 7 (cec) and 9 (Pi 4 intr2, kernel L2 controller) are
// intentionally skipped.
#define BCM_DISPLAY_HDMI_REG_HDMI   0U
#define BCM_DISPLAY_HDMI_REG_DVP    1U
#define BCM_DISPLAY_HDMI_REG_PHY    2U
#define BCM_DISPLAY_HDMI_REG_RM     3U
#define BCM_DISPLAY_HDMI_REG_PACKET 4U
#define BCM_DISPLAY_HDMI_REG_CSC    6U
#define BCM_DISPLAY_HDMI_REG_HD     8U
#define BCM_DISPLAY_HDMI_MIN_REGS   9U

// Minimum register window sizes checked before mapping each block.
#define BCM_DISPLAY_SCALER_MIN_BYTES \
    (BCM_DISPLAY_SCALER_DLIST_OFFSET + (BCM_DISPLAY_DLIST_SLOT_1 + BCM_DISPLAY_DLIST_WORDS) * sizeof(uint32_t))
#define BCM_DISPLAY_PV_MIN_BYTES     0x98U
#define BCM_DISPLAY_HDMI_MIN_BYTES   0x1A0U
#define BCM_DISPLAY_DVP_MIN_BYTES    0x100U
#define BCM_DISPLAY_PHY5_MIN_BYTES   0x60U
#define BCM_DISPLAY_PHY6_MIN_BYTES   0x198U
#define BCM_DISPLAY_RM_MIN_BYTES     0x20U
#define BCM_DISPLAY_PACKET_MIN_BYTES 0x6CU
#define BCM_DISPLAY_CSC_MIN_BYTES    0x30U
#define BCM_DISPLAY_HD_MIN_BYTES     0x4CU

// Shared register offset for Pixel Valve interrupt status on both PV2 and PV0.
#define BCM_DISPLAY_PV_INTSTAT_OFFSET 0x28U
#define BCM_DISPLAY_PV_INT_VFP_START  (1U << 7)

// Resource table indices passed to BcmDisplayPvFastInterrupt.
#define BCM_DISPLAY_IRQ_IO_PV       0U
#define BCM_DISPLAY_IRQ_MEM_SHARED  0U

// Fallback worker poll interval while a display list update waits for scanout.
#define BCM_DISPLAY_POLL_PERIOD_NS UINT64_C(16000000)

// How long a display list may stay untaken before the worker reports it. A
// working scaler takes a new list at the next frame start, which comes every
// 16.7 ms at 60 Hz, so 200 ms is 12 frames. The worker reads the active list
// word before it reports, so a worker that runs late never reports a list the
// scaler did take.
#define BCM_DISPLAY_LIST_TAKE_TIMEOUT_NS UINT64_C(200000000)

// How long after the first report of an untaken list the worker reads the
// registers again. A frame at 60 Hz takes 16.7 ms, so counters that move
// while frames run have moved by then. While a list is pending the worker
// runs at least every BCM_DISPLAY_POLL_PERIOD_NS, so the second reading
// comes on a later worker run and the worker never sleeps for it.
#define BCM_DISPLAY_SECOND_SAMPLE_DELAY_NS UINT64_C(16000000)

// DMA upper address limits passed to DMAOpen.
#define BCM_DISPLAY_BCM2711_DMA_LIMIT UINT64_MAX
#define BCM_DISPLAY_BCM2712_DMA_LIMIT ((UINT64_C(1) << 36) - 1U)

// Maximum single image size and alignment in bytes.
#define BCM_DISPLAY_PAGE_SIZE 4096U

// How scanout image memory is backed. Scattered uses ordinary SHM pages mapped
// through an IOMMU (Pi 5 iommu4). Contiguous uses DMAAllocate from the device
// pool for direct physical DMA (Pi 4).
enum BcmDisplayImageBacking {
    BcmDisplayBackingScattered = 1,
    BcmDisplayBackingContiguous
};

// Tracks how far BcmDisplayStorageDestroy has progressed so a failed retry
// never repeats a finished revoke or release.
enum BcmDisplayImageReleaseStep {
    BcmDisplayImageLive = 0,
    BcmDisplayImageTokenRevoked,
    BcmDisplayImageMappingRemoved,
    BcmDisplayImageMemoryReleased
};

// Backend record stored in DisplayImageStorage.Storage.
struct BcmDisplayImage {
    enum BcmDisplayImageBacking     Backing;
    enum BcmDisplayImageReleaseStep ReleaseStep;
    OSHandle_t                      ShmHandle;
    struct DMAMapping*              Mapping;
    struct DMABuffer*               Buffer;
    GrantToken_t                    Token;
    uint64_t                        DeviceAddress;
    uint64_t                        Size;
};

// Progress of BcmDisplayPlatformStart. Each value means that step and every
// earlier step succeeded. Prepared is set with the first prepared node, and
// PreparedNodeCount in struct BcmDisplayDevice tells how many nodes are
// prepared. BcmDisplayPlatformStop unwinds in reverse order.
// Every step up to InterruptsReserved can fail without writing a display
// register, so they all run before syslogd is inhibited and before the
// firmware is told to stop driving the display. That stop cannot be undone.
enum BcmDisplayStartStep {
    BcmDisplayStartNone = 0,
    BcmDisplayStartPrepared,
    BcmDisplayStartScalerMapped,
    BcmDisplayStartScalerProbed,
    BcmDisplayStartPvAndHdmiMapped,
    BcmDisplayStartDmaOpen,
    BcmDisplayStartStarted,
    BcmDisplayStartInterruptsReserved,
    BcmDisplayStartSysLogInhibited,
    BcmDisplayStartFirmwareStopped,
    BcmDisplayStartInterruptsEnabled,
    BcmDisplayStartHardwareInit
};

// Progress of BcmDisplayServiceStart.
enum BcmDisplayServiceStep {
    BcmDisplayServiceNone = 0,
    BcmDisplayServiceCreated,
    BcmDisplayServiceAttached
};

// Tracks whether syslogd draws on the boot framebuffer.
// Active: syslogd may draw.
// Inhibited: this module inhibited syslogd and may lift it again.
// InhibitedForBoot: the firmware was told to stop driving the display, so the
//                   boot framebuffer may be reused by the firmware. syslogd
//                   stays inhibited for the rest of the boot (design section 9).
enum BcmDisplaySysLogState {
    BcmDisplaySysLogActive = 0,
    BcmDisplaySysLogInhibited,
    BcmDisplaySysLogInhibitedForBoot
};

// Overall lifecycle of the display device inside the module.
enum BcmDisplayDeviceStage {
    BcmDisplayDeviceCollecting = 0,
    BcmDisplayDeviceServing,
    BcmDisplayDeviceStopped
};

// Kind of list change waiting to be confirmed by the worker.
enum BcmDisplayPendingAction {
    BcmDisplayPendingNone = 0,
    BcmDisplayPendingScanout,
    BcmDisplayPendingDisable
};

// How far the worker has checked a pending display list against
// BCM_DISPLAY_LIST_TAKE_TIMEOUT_NS.
// NotSeen: The list was given to the scaler and the worker has not run since.
// Timing: The worker noted the time it first saw the list in PendingSince.
// FirstSampleLogged: The list stayed untaken too long. The worker logged the
//                    report with the first register reading and noted the
//                    time in FirstSampleAt.
// Reported: The worker logged the second register reading, taken at least
//           BCM_DISPLAY_SECOND_SAMPLE_DELAY_NS after the first, or the
//           first reading failed. Nothing more is logged for this list.
enum BcmDisplayPendingCheck {
    BcmDisplayPendingNotSeen = 0,
    BcmDisplayPendingTiming,
    BcmDisplayPendingFirstSampleLogged,
    BcmDisplayPendingReported
};

// Whether frame interrupts have arrived since the last output start.
// Off: The output has not been started, or it was disabled.
// StartNotTimed: The output was started, but the clock could not be read
//                then. The next worker run notes its own time as the start.
// Waiting: The output was started at OutputStartedAt and no frame interrupt
//          has arrived yet.
// Arriving: The first frame interrupt arrived and the worker logged it.
enum BcmDisplayFrameWatch {
    BcmDisplayFramesOff = 0,
    BcmDisplayFramesStartNotTimed,
    BcmDisplayFramesWaiting,
    BcmDisplayFramesArriving
};

// State of the single HDMI0 output. SlotUses has fixed addresses because
// active struct DMAUse tokens must never be copied (ddk/dma.h).
// FramesSinceStart counts the frame interrupts the worker has taken since
// OutputStartedAt (monotonic time in ns).
struct BcmDisplayOutputState {
    enum BcmDisplayPendingAction PendingAction;
    int                          ActiveSlotIdx;
    int                          PendingSlotIdx;
    uint32_t                     PendingSlotWord;
    uint64_t                     PendingSequence;
    enum BcmDisplayPendingCheck  PendingCheck;
    uint64_t                     PendingSince;
    uint64_t                     FirstSampleAt;
    enum BcmDisplayFrameWatch    FrameWatch;
    uint64_t                     OutputStartedAt;
    uint64_t                     FramesSinceStart;
    struct DMAUse                SlotUses[2];
};

// Memory shared with BcmDisplayPvFastInterrupt.
struct BcmDisplayInterruptShared {
    atomic_uint FrameCount;
    atomic_uint Failures;
};

// Mapped register windows owned by the device record.
struct BcmDisplayIoWindows {
    DeviceIo_t Scaler;
    DeviceIo_t PixelValve;
    DeviceIo_t Hdmi;
    DeviceIo_t Dvp;
    DeviceIo_t Phy;
    DeviceIo_t Rm;
    DeviceIo_t Packet;
    DeviceIo_t Csc;
    DeviceIo_t Hd;
};

// The graphics contract the render sources use (protocols/contracts/graphics.gr).
// The module asks for version 2 and feature bit 4, the progress records, when
// it opens its graphics session, so a service without them refuses the open.
#define BCM_DISPLAY_GRAPHICS_VERSION          2U
#define BCM_DISPLAY_GRAPHICS_FEATURE_PROGRESS (UINT64_C(1) << 4)

// How long the setup job waits for deviced to name the driver of a graphics
// device. deviced answers get_devices_by_protocol with one event for each
// device and no event that says it is done, so a device that is not there
// costs the whole wait.
#define BCM_DISPLAY_GRAPHICS_LOOKUP_TIMEOUT_NS UINT64_C(2000000000)

// How long the setup job and the unload wait for an answer of the graphics
// service. The service answers open, open_progress and close from its tables
// without waiting, so a missing answer means that it does not run.
#define BCM_DISPLAY_GRAPHICS_CALL_TIMEOUT_MS 1000U

// How many graphics devices the module keeps a graphics session with. The
// render wait design has one GPU (section 12), so one would do.
#define BCM_DISPLAY_GRAPHICS_SESSIONS 4U

// Where a render source is in its life.
// Queued: Attach stored it. The setup job has not started on it.
// SettingUp: The setup job works on it: it finds the graphics driver, asks
//            for the progress record and maps it.
// Ready: The setup job reported it to display-common, which holds it until
//        it calls Destroy. The record is mapped.
enum BcmDisplaySourceState {
    BcmDisplaySourceQueued = 0,
    BcmDisplaySourceSettingUp,
    BcmDisplaySourceReady
};

// One render source: the progress record of the graphics session that
// imported an image (docs/display-render-wait-design.md, R4). display-common
// gets a pointer to it as the source of the image.
// Next: The next source in the queue of the setup job, while Queued.
// Image, GraphicsDeviceId, SharedToken: The request of Attach.
// SessionGeneration: The generation of the importing graphics session, as
//                    open_progress returned it.
// RecordHandle: The attachment of the record token.
// Record: The read-only mapping of the record.
struct BcmDisplayRenderSource {
    struct BcmDisplayRenderSource*  Next;
    enum BcmDisplaySourceState      State;
    struct DisplayImageKey          Image;
    uuid_t                          GraphicsDeviceId;
    GrantToken_t                    SharedToken;
    uint64_t                        SessionGeneration;
    OSHandle_t                      RecordHandle;
    const GraphicsProgressRecord_t* Record;
};

// Where the setup job is in its life.
// Running: It takes queued sources.
// Stopping: The module unloads. Attach refuses new sources, and the job
//           reports every queued source as cancelled and ends.
enum BcmDisplaySetupState {
    BcmDisplaySetupRunning = 0,
    BcmDisplaySetupStopping
};

// The search of the setup job for the driver of one graphics device.
// Idle: No search runs. A protocol_device event is not wanted.
// Waiting: The job asked deviced and waits for the event that names
//          SearchDeviceId.
// Found: The event came, and FoundDriverId holds the driver.
enum BcmDisplaySearchState {
    BcmDisplaySearchIdle = 0,
    BcmDisplaySearchWaiting,
    BcmDisplaySearchFound
};

// Whether deviced was asked to send the module its device events.
// NotAsked: The request was not sent yet, or it could not be sent. deviced
//           does not know the module as a client, so it cannot send the
//           protocol_device events that answer a search.
// Asked: The request was sent. It is sent once and holds until the module
//        ends.
enum BcmDisplayDeviceEventsState {
    BcmDisplayDeviceEventsNotAsked = 0,
    BcmDisplayDeviceEventsAsked
};

// Whether an entry of the graphics session table holds an open session, and
// with it the session handle the module imported.
enum BcmDisplayGraphicsSessionState {
    BcmDisplayGraphicsSessionFree = 0,
    BcmDisplayGraphicsSessionOpen
};

// The graphics session of the module with one graphics device. The graphics
// service gives each caller one session, so the module opens one for each
// device and keeps it until it unloads. DeviceGeneration, Slot and
// Generation are the fields of the session reference (GraphicsSessionRef in
// graphics_types.gr). Handle is the session handle imported from the token of
// open. The graphics service ends the session when it is closed, also by the
// end of the module's process.
struct BcmDisplayGraphicsSession {
    enum BcmDisplayGraphicsSessionState State;
    uuid_t                              DeviceId;
    uuid_t                              DriverId;
    uint64_t                            DeviceGeneration;
    uint32_t                            Slot;
    uint64_t                            Generation;
    OSHandle_t                          Handle;
};

// The state of the setup job (render.c).
// Lock: Guards State, the queue and the search. It is held only for short
// steps that do not wait, because the job that reads the module's IPC
// replies also takes it (BcmDisplayRenderDeviceFound).
// Changed: Signalled when a source is queued, a search ends or the job must
//          stop.
// QueueHead, QueueTail: The queued sources, the oldest first.
// DeviceEvents: Only the setup job touches it, so Lock does not guard it.
// Sessions: Only the setup job and the unload touch them, never at the same
//           time, so Lock does not guard them.
struct BcmDisplayRenderSetup {
    struct usched_mtx                Lock;
    struct usched_cnd                Changed;
    enum BcmDisplaySetupState        State;
    struct BcmDisplayRenderSource*   QueueHead;
    struct BcmDisplayRenderSource*   QueueTail;
    enum BcmDisplaySearchState       Search;
    uuid_t                           SearchDeviceId;
    uuid_t                           FoundDriverId;
    enum BcmDisplayDeviceEventsState DeviceEvents;
    struct BcmDisplayGraphicsSession Sessions[BCM_DISPLAY_GRAPHICS_SESSIONS];
};

// Where the render wait job is in its life (render_wait.c, R8 of
// docs/display-render-wait-design.md).
// Idle: No held present needs a wait. The job sleeps on Changed until the
//       worker ran with a present held.
// Looking: The worker ran with a present held, or the job must look again.
//          The job reads the held present from display-common under
//          ModuleLock.
// Waiting: The job waits on the Changes word of Source, without a lock,
//          until the word changes or is woken, or until Deadline.
// Failed: A futex call failed. The job waits for nothing more until the
//         unload, and the worker polls held presents every
//         BCM_DISPLAY_POLL_PERIOD_NS, as it did before the job existed.
// Stopping: The unload asked the job to end.
enum BcmDisplayRenderWaitState {
    BcmDisplayRenderWaitIdle = 0,
    BcmDisplayRenderWaitLooking,
    BcmDisplayRenderWaitWaiting,
    BcmDisplayRenderWaitFailed,
    BcmDisplayRenderWaitStopping
};

// Whether the render wait job logged the first wait that a wake of a record
// ended. The line shows in a board log that the futex path ran.
enum BcmDisplayRecordWakeNote {
    BcmDisplayRecordWakeNotLogged = 0,
    BcmDisplayRecordWakeLogged
};

// The state of the render wait job (render_wait.c).
// Changed: Signalled under ModuleLock when the worker ran with a present
//          held, or when the unload stops the job. The job waits on it with
//          ModuleLock as its mutex.
// State, Deadline, WakeNote: Guarded by ModuleLock.
// Source: The render source whose record the job waits on, while Waiting.
//         The job sets it under ModuleLock. BcmDisplayRenderWaitForget clears
//         it before the record is released. That call runs on display-common's
//         executor, which does not always hold ModuleLock. The module has one
//         execution unit and a job runs until it waits (main.c), so the two
//         never run at the same time.
// Deadline: The deadline of the wait, monotonic time in nanoseconds.
struct BcmDisplayRenderWaitJob {
    struct usched_cnd                    Changed;
    enum BcmDisplayRenderWaitState       State;
    const struct BcmDisplayRenderSource* Source;
    uint64_t                             Deadline;
    enum BcmDisplayRecordWakeNote        WakeNote;
};

// Module state for the single BCM2711 or BCM2712 display pipeline.
// ModuleLock: The module lock of main.c. The setup job takes it to report a
//             render source to display-common, the render wait job to read
//             the held present, and the cleanup job of the session handles
//             to end a session.
// SessionHandles: The handle service of the session handles
//                 (session_handle/service.h).
struct BcmDisplayDevice {
    PlatformDevice_t*                Nodes[BcmDisplayNodeCount];
    enum BcmDisplaySoC               SoC;
    enum BcmDisplayDeviceStage       Stage;
    enum BcmDisplayStartStep         StartStep;
    uint32_t                         PreparedNodeCount;
    enum BcmDisplayServiceStep       ServiceStep;
    enum BcmDisplaySysLogState       SysLogState;
    int                              EventDescriptor;
    struct BcmDisplayIoWindows       Io;
    DeviceInterrupt_t                FrameInterrupt;
    struct BcmDisplayInterruptShared InterruptShared;
    struct DMAContext*               Dma;
    enum BcmDisplayImageBacking      Backing;
    struct BcmDisplayHw*             Hw;
    struct DisplayService*           Display;
    gracht_server_t*                 Server;
    DisplayAuthenticateFn            Authenticate;
    void                             (*WakeWorker)(void);
    struct BcmDisplayOutputState     Output;
    struct usched_mtx*               ModuleLock;
    struct BcmDisplayRenderSetup     Render;
    struct BcmDisplayRenderWaitJob   RenderWait;
    struct SessionHandleService      SessionHandles;
};

/////////////////////////////////////////////////////////////////////////////
// storage.c

/**
 * @brief Selects scattered IOMMU backing when DMAContextGetFlags reports
 * DMA_CONTEXT_TRANSLATED, otherwise contiguous device-pool backing.
 */
__EXTERN oserr_t
BcmDisplayStorageSelectBacking(
    _In_  struct DMAContext*           dma,
    _Out_ enum BcmDisplayImageBacking* backingOut);

/**
 * @brief Allocates scanout storage of at least size bytes and creates a
 * reusable read/write SHM grant token restricted to receiver.
 */
__EXTERN oserr_t
BcmDisplayStorageCreate(
    _In_  struct DMAContext*          dma,
    _In_  enum BcmDisplayImageBacking backing,
    _In_  uint64_t                    size,
    _In_  uint64_t                    receiver,
    _Out_ struct DisplayImageStorage* storageOut);

/**
 * @brief Revokes the grant token, unmaps and frees the image storage, and
 * frees the tracking record. Safe to call again after a partial failure.
 */
__EXTERN oserr_t
BcmDisplayStorageDestroy(
    _In_ struct BcmDisplayImage* image);

/**
 * @brief Creates the shared token of a live image: a reusable read/write SHM
 * grant token for the whole storage that any process can attach (receiver
 * Any during bring-up). The caller keeps it and revokes it with
 * BcmDisplayStorageUnshare before BcmDisplayStorageDestroy.
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument or an image whose
 *         release has started, or the error of OSGrantTokenCreate (logged).
 */
__EXTERN oserr_t
BcmDisplayStorageShare(
    _In_  struct BcmDisplayImage* image,
    _Out_ GrantToken_t*           tokenOut);

/**
 * @brief Revokes a shared token from BcmDisplayStorageShare. Attachments made
 * before stay valid.
 * @return OS_EOK, OS_EINVALPARAMS for a missing token, or the error of
 *         OSGrantTokenRevoke (logged). The token stays valid on failure.
 */
__EXTERN oserr_t
BcmDisplayStorageUnshare(
    _In_ const GrantToken_t* token);

/**
 * @brief Marks a scattered image mapping as in use by scanout hardware.
 * No-op for contiguous DMAAllocate buffers.
 */
__EXTERN oserr_t
BcmDisplayStorageBeginUse(
    _In_    struct BcmDisplayImage* image,
    _InOut_ struct DMAUse*          use);

/**
 * @brief Ends an active scanout use of a scattered image mapping.
 * No-op for contiguous DMAAllocate buffers.
 */
__EXTERN oserr_t
BcmDisplayStorageEndUse(
    _InOut_ struct DMAUse* use);

/////////////////////////////////////////////////////////////////////////////
// interrupt.c

/**
 * @brief Fast interrupt handler installed on the Pixel Valve interrupt line.
 * Acknowledges VFP_START, increments FrameCount and signals the module event.
 * Uses no globals, no library calls and no string literals.
 */
__EXTERN irqstatus_t
BcmDisplayPvFastInterrupt(
    _In_ InterruptFunctionTable_t* table,
    _In_ void*                     context);

/**
 * @brief Reserves the Pixel Valve frame interrupt line and installs the fast
 * handler and its resources. Delivery stays off until BcmDisplayInterruptEnable.
 * Writes no display register. Destroys the line again on failure.
 */
__EXTERN oserr_t
BcmDisplayInterruptRegister(
    _In_ struct BcmDisplayDevice* device);

/**
 * @brief Turns on delivery of the reserved Pixel Valve frame interrupt line.
 * The line stays reserved on failure, BcmDisplayInterruptDestroy frees it.
 */
__EXTERN oserr_t
BcmDisplayInterruptEnable(
    _In_ struct BcmDisplayDevice* device);

/**
 * @brief Disables and releases the Pixel Valve frame interrupt line.
 */
__EXTERN oserr_t
BcmDisplayInterruptDestroy(
    _In_ struct BcmDisplayDevice* device);

/**
 * @brief Takes and resets the pending frame count and logs any handler errors.
 */
__EXTERN uint32_t
BcmDisplayInterruptTake(
    _In_ struct BcmDisplayDevice* device);

/////////////////////////////////////////////////////////////////////////////
// platform.c

/**
 * @brief Matches a platform device compatible string list against the three
 * BCM2711 or BCM2712 display nodes.
 */
__EXTERN oserr_t
BcmDisplayClassifyNode(
    _In_  const PlatformDevice_t*  platform,
    _Out_ enum BcmDisplaySoC*      socOut,
    _Out_ enum BcmDisplayNodeSlot* slotOut);

/**
 * @brief Runs hardware start steps from DevicePrepare through InitScaler
 * (enum BcmDisplayStartStep). Rolls back completed steps on failure. After
 * the firmware was told to stop, a failure leaves the screen dark and logs
 * one line that says so.
 */
__EXTERN oserr_t
BcmDisplayPlatformStart(
    _In_ struct BcmDisplayDevice* device);

/**
 * @brief Unwinds hardware start steps in reverse order from StartStep. Stops
 * at the first step that fails, so a later call goes on with that step. Each
 * node gets DeviceStop once. syslogd is never uninhibited after the firmware
 * was told to stop.
 */
__EXTERN oserr_t
BcmDisplayPlatformStop(
    _In_ struct BcmDisplayDevice* device);

/////////////////////////////////////////////////////////////////////////////
// service.c

/**
 * @brief Creates the display-common service and attaches the display contract.
 */
__EXTERN oserr_t
BcmDisplayServiceStart(
    _In_ struct BcmDisplayDevice* device,
    _In_ uint64_t                 now);

/**
 * @brief Detaches the display contract and destroys the display-common service.
 * Returns OS_EBUSY while scanout still reads an image.
 */
__EXTERN oserr_t
BcmDisplayServiceStop(
    _In_ struct BcmDisplayDevice* device);

/**
 * @brief Handles collected frame interrupts, confirms active display list
 * transitions, checks the held presents with the time now
 * (DisplayServiceRenderProgress) and retries deferred display-common
 * cleanups.
 */
__EXTERN void
BcmDisplayServiceStep(
    _In_ struct BcmDisplayDevice* device,
    _In_ uint64_t                 now);

/**
 * @brief Tells the worker whether it must run again after
 * BCM_DISPLAY_POLL_PERIOD_NS without a wake-up: while the scaler has not
 * taken a list, and while display-common holds a present that waits for
 * rendering (DisplayServiceRenderWaiting) and the render wait job does not
 * work (BcmDisplayRenderWaitWorks).
 */
__EXTERN bool
BcmDisplayServiceNeedsPoll(
    _In_ struct BcmDisplayDevice* device);

/////////////////////////////////////////////////////////////////////////////
// session_handle.c

/**
 * @brief The session handle calls the module gives display-common
 * (struct DisplaySessionHandleOps), with device as their context. Create
 * and Revoke are SessionHandleCreate and SessionHandleRevoke of
 * session_handle/service.h. Both run on display-common's executor and do
 * not wait.
 */
__EXTERN struct DisplaySessionHandleOps
BcmDisplaySessionHandleCalls(
    _In_ struct BcmDisplayDevice* device);

/**
 * @brief Starts the handle service of the session handles
 * (SessionHandleServiceStart) with ModuleLock as its lock. For each closed
 * handle its cleanup job calls DisplayServiceSessionHandleClosed. Called by
 * main.c before BcmDisplayServiceStart, with ModuleLock held. main.c stops
 * and closes SessionHandles itself.
 * @param jobOut Receives the cleanup job, which main.c joins at the unload.
 * @return OS_EOK, or the first error (logged).
 */
__EXTERN oserr_t
BcmDisplaySessionHandlesStart(
    _In_  struct BcmDisplayDevice* device,
    _Out_ uuid_t*                  jobOut);

/////////////////////////////////////////////////////////////////////////////
// render.c

/**
 * @brief The render source calls the module gives display-common
 * (struct DisplayRenderSourceOps).
 */
__EXTERN const struct DisplayRenderSourceOps*
BcmDisplayRenderSourceOps(void);

/**
 * @brief Sets up the lock, the condition and the empty queue of the setup
 * job. Called once by OnLoad, before the job is queued.
 */
__EXTERN void
BcmDisplayRenderInitialize(
    _In_ struct BcmDisplayDevice* device);

/**
 * @brief The body of the setup job. It waits for queued sources and sets up
 * one after the other (BcmDisplayRenderSetupNext) until
 * BcmDisplayRenderStop was called and the queue is empty. Takes no lock
 * when it is called.
 */
__EXTERN void
BcmDisplayRenderSetupJob(
    _In_ void* argument,
    _In_ void* cancellationToken);

/**
 * @brief Sets up the oldest queued source: finds the graphics driver
 * through deviced, opens the module's graphics session, asks for the
 * progress record (open_progress), attaches the record token and maps the
 * record read-only. Then it reports the result to display-common
 * (DisplayServiceRenderSourceDone) under ModuleLock. Every failure is logged
 * and reported as a failed attach. After BcmDisplayRenderStop the source is
 * reported as cancelled without a call.
 * Called without a lock. It takes Render.Lock and ModuleLock itself, and
 * holds neither while it waits for an answer.
 * @return true when a source was taken, false when the queue was empty.
 */
__EXTERN bool
BcmDisplayRenderSetupNext(
    _In_ struct BcmDisplayDevice* device);

/**
 * @brief Notes the answer of deviced to the search of the setup job: one
 * device and the driver that serves protocolId. Called from the
 * protocol_device event, on the job that reads the module's IPC replies. It
 * takes only Render.Lock, never ModuleLock.
 */
__EXTERN void
BcmDisplayRenderDeviceFound(
    _In_ struct BcmDisplayDevice* device,
    _In_ uuid_t                   deviceId,
    _In_ uuid_t                   driverId,
    _In_ uint16_t                 protocolId);

/**
 * @brief Tells the setup job to stop: Attach refuses new sources, and the
 * job reports the queued ones as cancelled and ends. Takes Render.Lock.
 */
__EXTERN void
BcmDisplayRenderStop(
    _In_ struct BcmDisplayDevice* device);

/**
 * @brief Closes every graphics session the setup job opened. Called by the
 * unload after the setup job ended, without a lock. A failure is logged,
 * and the session is forgotten, because the module does not come back.
 */
__EXTERN void
BcmDisplayRenderCloseSessions(
    _In_ struct BcmDisplayDevice* device);

/////////////////////////////////////////////////////////////////////////////
// render_wait.c

/**
 * @brief Sets up the condition and the state of the render wait job. Called
 * once by OnLoad, before the job is queued.
 */
__EXTERN void
BcmDisplayRenderWaitInitialize(
    _In_ struct BcmDisplayDevice* device);

/**
 * @brief The body of the render wait job. It sleeps until the worker ran
 * with a present held, and then waits for that present's record
 * (BcmDisplayRenderWaitNext), until BcmDisplayRenderWaitStop. Takes no lock
 * when it is called.
 */
__EXTERN void
BcmDisplayRenderWaitJob(
    _In_ void* argument,
    _In_ void* cancellationToken);

/**
 * @brief One look of the render wait job, when its state is Looking. It
 * reads the held present with the earliest deadline from display-common
 * (DisplayServiceRenderWaiting) under ModuleLock. A deadline of zero wakes
 * the worker at once. Otherwise it waits without a lock on the Changes word
 * of the present's record, with the Changes value display-common read last,
 * until that deadline. Then it wakes the worker, unless the module itself
 * asked it to look again. Called without a lock.
 */
__EXTERN void
BcmDisplayRenderWaitNext(
    _In_ struct BcmDisplayDevice* device);

/**
 * @brief Called by the worker under ModuleLock after each step. When a
 * present is held, an idle job starts to look. When the job waits for a
 * present that display-common no longer reports as the earliest one, the
 * worker wakes the record's word so the job looks again.
 */
__EXTERN void
BcmDisplayRenderWaitStepped(
    _In_ struct BcmDisplayDevice* device);

/**
 * @brief Tells whether the render wait job replaces the worker's poll of
 * held presents: it neither failed nor stopped. Called under ModuleLock.
 */
__EXTERN bool
BcmDisplayRenderWaitWorks(
    _In_ struct BcmDisplayDevice* device);

/**
 * @brief Called before the record of a render source is released. When the
 * job waits on that record, it forgets the source and the record's word is
 * woken, so the job looks again and never waits on a record that is gone.
 * Runs on display-common's executor and takes no lock (see struct
 * BcmDisplayRenderWaitJob).
 */
__EXTERN void
BcmDisplayRenderWaitForget(
    _In_ struct BcmDisplayDevice*             device,
    _In_ const struct BcmDisplayRenderSource* source);

/**
 * @brief Tells the render wait job to end. Takes ModuleLock, wakes the word
 * the job waits on, and wakes the job when it sleeps. The unload joins the
 * job after this call.
 */
__EXTERN void
BcmDisplayRenderWaitStop(
    _In_ struct BcmDisplayDevice* device);

#endif //!__BCM_DISPLAY_MODULE_DEVICE_H__
