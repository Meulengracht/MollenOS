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
 * VirtIO-GPU device state
 * - Structures, lifecycle enums, limits and internal declarations shared
 *   across the virtio-gpu module files.
 */

#ifndef __VIRTIO_GPU_DEVICE_H__
#define __VIRTIO_GPU_DEVICE_H__

#include <ddk/display/protocol.h>
#include <ddk/display/service.h>
#include <ddk/dma/dma.h>
#include <ddk/interrupts/interrupt.h>
#include <ddk/session-handle/service.h>
#include <ddk/virtio/virtio.h>
#include <os/types/grants.h>
#include <os/types/handle.h>
#include <os/usched/mutex.h>
#include <stdatomic.h>

#include "protocol.h"

// Most bytes one 2D image may take. Enough for 3840x2160 at 4 bytes per pixel
// (~31.6 MiB) rounded up to 32 MiB.
#define VIRTIO_GPU_MAX_IMAGE_BYTES    (32U * 1024U * 1024U)

// VirtIO-GPU linear rows use 32-bit pixels (4 bytes per pixel).
#define VIRTIO_GPU_STRIDE_ALIGNMENT   DISPLAY_BYTES_PER_PIXEL

// Maximum modes exposed per output from pmode + EDID parsing.
#define VIRTIO_GPU_MAX_MODES          32U

// Refresh rate reported when VirtIO-GPU does not carry timing data (60 Hz).
#define VIRTIO_GPU_DEFAULT_REFRESH_MHZ 60000U

// Virtqueue indices defined by VirtIO 1.2 section 5.7.2.
#define VIRTIO_GPU_CONTROL_QUEUE      0U
#define VIRTIO_GPU_CURSOR_QUEUE       1U

// Requested descriptor count for control and cursor split queues.
#define VIRTIO_GPU_QUEUE_SIZE         64U

// Size of the DMA buffers used for control and cursor command/response pairs.
#define VIRTIO_GPU_CONTROL_BUFFER_SIZE 4096U
#define VIRTIO_GPU_CURSOR_BUFFER_SIZE  4096U

// Maximum wait for a single control or cursor command completion.
#define VIRTIO_GPU_CMD_TIMEOUT_NS     2000000000ULL

/**
 * Overall lifecycle stage of the module.
 */
enum VirtioGpuDeviceStage {
    VirtioGpuStageEmpty = 0,
    VirtioGpuStageServing,
    VirtioGpuStageStopped
};

/**
 * Progress of the display-common service inside the module.
 */
enum VirtioGpuServiceStep {
    VirtioGpuServiceNone = 0,
    VirtioGpuServiceCreated,
    VirtioGpuServiceAttached
};

/**
 * Whether syslogd has been asked to stop drawing on the boot framebuffer.
 */
enum VirtioGpuSysLogState {
    VirtioGpuSysLogDrawing = 0,
    VirtioGpuSysLogAsked
};

/**
 * Whether PCI interrupts are registered for the device.
 */
enum VirtioGpuInterruptState {
    VirtioGpuInterruptNone = 0,
    VirtioGpuInterruptRegistered
};

/**
 * Whether the device reported a configuration change that the worker has not
 * processed yet.
 */
enum VirtioGpuConfigEventState {
    VirtioGpuConfigEventIdle = 0,
    VirtioGpuConfigEventPending
};

/**
 * Cleanup progress of one 2D image. Each transition happens once so retries
 * from DisplayServiceCollect resume safely at the first incomplete step.
 */
enum VirtioGpuImageState {
    VirtioGpuImageLive = 0,
    VirtioGpuImageTokenRevoked,
    VirtioGpuImageBackingDetached,
    VirtioGpuImageResourceUnrefed,
    VirtioGpuImageUnmapped,
    VirtioGpuImageReleased
};

/**
 * Whether an output has a completed list waiting to be reported to
 * display-common by the worker.
 */
enum VirtioGpuReportState {
    VirtioGpuReportNone = 0,
    VirtioGpuReportPending
};

/**
 * Whether an output currently shows a hardware cursor image.
 */
enum VirtioGpuCursorState {
    VirtioGpuCursorHidden = 0,
    VirtioGpuCursorVisible
};

/**
 * Shared with the kernel-remapped fast interrupt handler. Only fields inside
 * this structure and the mapped ISR I/O space may be touched in OnFastInterrupt.
 */
typedef struct VirtioGpuInterruptResource {
    uint32_t           IsrOffset;
    int                MsixEnabled;
    _Atomic(uint32_t)  PendingStatus;
} VirtioGpuInterruptResource_t;

/**
 * One VirtIO-GPU 2D scanout or cursor image backed by SHM memory and mapped
 * into the device's DMA context.
 */
struct VirtioGpuImage {
    uint32_t                 ResourceId;
    uint32_t                 ResourceWidth;
    uint32_t                 Height;
    uint32_t                 Stride;
    uint64_t                 Offset;
    uint64_t                 Size;
    OSHandle_t               ShmHandle;
    struct DMAMapping*       Mapping;
    GrantToken_t             Token;
    enum VirtioGpuImageState State;
};

/**
 * Cached state of one VirtIO-GPU scanout output.
 */
struct VirtioGpuOutput {
    enum DisplayOutputState   State;
    uint32_t                  ListNumber;
    uint32_t                  ModeCount;
    struct DisplayMode        Modes[VIRTIO_GPU_MAX_MODES];
    uint32_t                  ActiveResourceId;
    struct VirtioGpuImage*    ShownImage;
    uint32_t                  ShownWidth;
    uint32_t                  ShownHeight;
    enum VirtioGpuReportState ReportState;
    uint64_t                  PendingSequence;
    uint64_t                  ShownAt;
    uint32_t                  DirtyFirst;
    uint32_t                  DirtyCount;
    enum VirtioGpuCursorState CursorState;
    uint32_t                  CursorResourceId;
    uint32_t                  CursorHotX;
    uint32_t                  CursorHotY;
};

/**
 * Complete state of one VirtIO-GPU PCI device.
 */
struct VirtioGpuDevice {
    BusDevice_t*                  BusDevice;
    uuid_t                        DeviceId;
    uint64_t                      StartedAt;
    VirtioPciTransport_t          Transport;
    VirtioSplitQueue_t*           ControlQueue;
    VirtioSplitQueue_t*           CursorQueue;
    struct DMABuffer*             ControlBuffer;
    struct DMABuffer*             CursorBuffer;
    DeviceInterrupt_t             Interrupt;
    VirtioGpuInterruptResource_t  InterruptResource;
    enum VirtioGpuInterruptState  InterruptState;
    int                           EventDescriptor;
    uint64_t                      DeviceFeatures;
    uint64_t                      Features;
    uint32_t                      NumScanouts;
    uint32_t                      NumCapsets;
    uint32_t                      OutputCount;
    uint32_t                      NextResourceId;
    uint32_t                      NextListNumber;
    struct VirtioGpuOutput        Outputs[DISPLAY_MAX_OUTPUTS];
    struct DisplayService*        Display;
    enum VirtioGpuServiceStep     ServiceStep;
    struct SessionHandleService   SessionHandles;
    gracht_server_t*              Server;
    DisplayAuthenticateFn         Authenticate;
    struct usched_mtx*            ModuleLock;
    _Atomic(int)                  ConfigEvent;
    oserr_t (*ReadClock)(_Out_ uint64_t* nowOut);
    void    (*WakeWorker)(void);
    oserr_t (*WaitQueue)(_In_ struct VirtioGpuDevice* device, _In_ uint64_t deadlineNs);
};

// Clock helper.
__EXTERN oserr_t
VirtioGpuReadClock(
    _Out_ uint64_t* nowOut);

// Interrupt registration and teardown (interrupt.c).
__EXTERN irqstatus_t
OnFastInterrupt(
    _In_ InterruptFunctionTable_t* interruptTable,
    _In_ InterruptResourceTable_t* resourceTable);

__EXTERN oserr_t
VirtioGpuRegisterInterrupt(
    _InOut_ struct VirtioGpuDevice* device);

__EXTERN oserr_t
VirtioGpuUnregisterInterrupt(
    _InOut_ struct VirtioGpuDevice* device);

// Hardware setup and teardown (device.c).
__EXTERN oserr_t
VirtioGpuHardwareStart(
    _InOut_ struct VirtioGpuDevice* device,
    _In_    BusDevice_t*            busDevice);

__EXTERN oserr_t
VirtioGpuHardwareStop(
    _InOut_ struct VirtioGpuDevice* device);

// Configuration and command helpers (command.c).
__EXTERN oserr_t
VirtioGpuReadConfig(
    _In_  struct VirtioGpuDevice* device,
    _Out_ VirtioGpuConfig_t*      configOut);

__EXTERN oserr_t
VirtioGpuAckEvents(
    _In_ struct VirtioGpuDevice* device,
    _In_ uint32_t                events);

__EXTERN oserr_t
VirtioGpuCmdGetDisplayInfo(
    _In_  struct VirtioGpuDevice*    device,
    _Out_ VirtioGpuRespDisplayInfo_t* infoOut);

__EXTERN oserr_t
VirtioGpuCmdGetEdid(
    _In_  struct VirtioGpuDevice* device,
    _In_  uint32_t                scanout,
    _Out_ VirtioGpuRespEdid_t*    edidOut);

__EXTERN oserr_t
VirtioGpuCmdResourceCreate2d(
    _In_ struct VirtioGpuDevice* device,
    _In_ uint32_t                resourceId,
    _In_ uint32_t                format,
    _In_ uint32_t                width,
    _In_ uint32_t                height);

__EXTERN oserr_t
VirtioGpuCmdResourceAttachBacking(
    _In_ struct VirtioGpuDevice*  device,
    _In_ uint32_t                 resourceId,
    _In_ const struct DMASegment* segments,
    _In_ uint32_t                 segmentCount);

__EXTERN oserr_t
VirtioGpuCmdResourceDetachBacking(
    _In_ struct VirtioGpuDevice* device,
    _In_ uint32_t                resourceId);

__EXTERN oserr_t
VirtioGpuCmdResourceUnref(
    _In_ struct VirtioGpuDevice* device,
    _In_ uint32_t                resourceId);

__EXTERN oserr_t
VirtioGpuCmdTransferToHost2d(
    _In_ struct VirtioGpuDevice* device,
    _In_ struct VirtioGpuImage*  image,
    _In_ uint32_t                x,
    _In_ uint32_t                y,
    _In_ uint32_t                width,
    _In_ uint32_t                height);

__EXTERN oserr_t
VirtioGpuCmdSetScanout(
    _In_ struct VirtioGpuDevice* device,
    _In_ uint32_t                scanoutId,
    _In_ uint32_t                resourceId,
    _In_ uint32_t                x,
    _In_ uint32_t                y,
    _In_ uint32_t                width,
    _In_ uint32_t                height);

__EXTERN oserr_t
VirtioGpuCmdResourceFlush(
    _In_ struct VirtioGpuDevice* device,
    _In_ uint32_t                resourceId,
    _In_ uint32_t                x,
    _In_ uint32_t                y,
    _In_ uint32_t                width,
    _In_ uint32_t                height);

__EXTERN oserr_t
VirtioGpuCmdUpdateCursor(
    _In_ struct VirtioGpuDevice* device,
    _In_ uint32_t                scanoutId,
    _In_ uint32_t                resourceId,
    _In_ uint32_t                x,
    _In_ uint32_t                y,
    _In_ uint32_t                hotX,
    _In_ uint32_t                hotY);

__EXTERN oserr_t
VirtioGpuCmdMoveCursor(
    _In_ struct VirtioGpuDevice* device,
    _In_ uint32_t                scanoutId,
    _In_ uint32_t                resourceId,
    _In_ uint32_t                x,
    _In_ uint32_t                y,
    _In_ uint32_t                hotX,
    _In_ uint32_t                hotY);

// Mode discovery and hotplug (modes.c).
__EXTERN oserr_t
VirtioGpuRefreshOutputs(
    _InOut_ struct VirtioGpuDevice* device,
    _In_    bool                    notifyClients);

// Image storage lifecycle (storage.c).
__EXTERN oserr_t
VirtioGpuStorageCreate(
    _In_  struct VirtioGpuDevice*               device,
    _In_  const struct DisplayImageDescription* description,
    _In_  uint64_t                              size,
    _In_  uint64_t                              receiver,
    _Out_ struct DisplayImageStorage*           storageOut);

__EXTERN oserr_t
VirtioGpuStorageDestroy(
    _In_    struct VirtioGpuDevice* device,
    _InOut_ struct VirtioGpuImage*  image);

__EXTERN oserr_t
VirtioGpuStorageShare(
    _In_  const struct VirtioGpuImage* image,
    _Out_ GrantToken_t*                tokenOut);

__EXTERN oserr_t
VirtioGpuStorageUnshare(
    _In_ const GrantToken_t* token);

// Session handle adapter (session_handle.c).
__EXTERN struct DisplaySessionHandleOps
VirtioGpuSessionHandleCalls(
    _In_ struct VirtioGpuDevice* device);

__EXTERN oserr_t
VirtioGpuSessionHandlesStart(
    _In_  struct VirtioGpuDevice* device,
    _Out_ uuid_t*                 jobOut);

// display-common backend and worker step (service.c).
__EXTERN oserr_t
VirtioGpuServiceStart(
    _InOut_ struct VirtioGpuDevice* device);

__EXTERN oserr_t
VirtioGpuServiceStop(
    _InOut_ struct VirtioGpuDevice* device);

__EXTERN void
VirtioGpuServiceStep(
    _InOut_ struct VirtioGpuDevice* device);

#endif //!__VIRTIO_GPU_DEVICE_H__
