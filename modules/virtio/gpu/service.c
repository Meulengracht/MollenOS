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
 * VirtIO-GPU display backend
 * - Implements display-common backend calls (scanout, mode-setting, dirty row
 *   updates, and hardware cursor plane) and the worker step that reports
 *   completed lists, flushes dirty rows, and processes display hotplug events.
 */

#include <os/syslog.h>
#include <os/time.h>
#include <stddef.h>

#include "device.h"

oserr_t
VirtioGpuReadClock(
    _Out_ uint64_t* nowOut)
{
    OSTimestamp_t time;
    oserr_t       status;

    status = OSGetTime(OSTimeSource_MONOTONIC, &time);
    if (status != OS_EOK) {
        return status;
    }
    *nowOut = (uint64_t)time.Seconds * NSEC_PER_SEC + (uint64_t)time.Nanoseconds;
    return OS_EOK;
}

static oserr_t
__DescribeOutput(
    _In_  void*                     context,
    _In_  uint32_t                  output,
    _Out_ struct DisplayOutputInfo* infoOut)
{
    const struct VirtioGpuDevice* device = context;
    const struct VirtioGpuOutput* slot;

    if (output >= device->OutputCount) {
        return OS_ENOENT;
    }
    slot = &device->Outputs[output];
    infoOut->State = slot->State;
    infoOut->ModeCount = slot->ModeCount;
    infoOut->ListNumber = slot->ListNumber;
    return OS_EOK;
}

static oserr_t
__DescribeMode(
    _In_  void*               context,
    _In_  uint32_t            output,
    _In_  uint32_t            index,
    _Out_ struct DisplayMode* modeOut)
{
    const struct VirtioGpuDevice* device = context;
    const struct VirtioGpuOutput* slot;

    if (output >= device->OutputCount) {
        return OS_ENOENT;
    }
    slot = &device->Outputs[output];
    if (index >= slot->ModeCount) {
        return OS_ENOENT;
    }
    *modeOut = slot->Modes[index];
    return OS_EOK;
}

static oserr_t
__CreateImage(
    _In_  void*                                 context,
    _In_  const struct DisplayImageDescription* description,
    _In_  uint64_t                              size,
    _In_  uint64_t                              receiver,
    _Out_ struct DisplayImageStorage*           storageOut)
{
    return VirtioGpuStorageCreate(context, description, size, receiver, storageOut);
}

static oserr_t
__DestroyImage(
    _In_ void*                             context,
    _In_ const struct DisplayImageStorage* storage)
{
    return VirtioGpuStorageDestroy(context, storage->Storage);
}

static oserr_t
__ShareImage(
    _In_  void*                             context,
    _In_  const struct DisplayImageStorage* storage,
    _Out_ GrantToken_t*                     tokenOut)
{
    (void)context;
    return VirtioGpuStorageShare(storage->Storage, tokenOut);
}

static oserr_t
__UnshareImage(
    _In_ void*                             context,
    _In_ const struct DisplayImageStorage* storage,
    _In_ const GrantToken_t*               token)
{
    (void)context;
    (void)storage;
    return VirtioGpuStorageUnshare(token);
}

static oserr_t
__CommitList(
    _InOut_ struct VirtioGpuDevice*      device,
    _In_    uint32_t                     output,
    _In_    const struct DisplayScanout* scanout,
    _In_    uint64_t                     sequence,
    _In_    bool                         alwaysSetScanout)
{
    struct VirtioGpuOutput* slot;
    struct VirtioGpuImage*  image;
    uint64_t                shownAt = 0;
    uint32_t                width;
    uint32_t                height;
    oserr_t                 status;

    if (output >= device->OutputCount) {
        return OS_ENOENT;
    }
    slot = &device->Outputs[output];
    if (slot->ReportState != VirtioGpuReportNone) {
        return OS_EBUSY;
    }

    if (scanout == NULL) {
        status = VirtioGpuCmdSetScanout(device, output, 0U, 0U, 0U, 0U, 0U);
        if (status != OS_EOK) {
            return status;
        }
        slot->ActiveResourceId = 0U;
        slot->ShownImage = NULL;
        slot->ShownWidth = 0U;
        slot->ShownHeight = 0U;
        slot->DirtyCount = 0U;
    } else {
        image = scanout->Storage;
        width = scanout->Description->Width;
        height = scanout->Description->Height;

        status = VirtioGpuCmdTransferToHost2d(device, image, 0U, 0U, width, height);
        if (status != OS_EOK) {
            return status;
        }
        if (alwaysSetScanout || slot->ActiveResourceId != image->ResourceId ||
            slot->ShownWidth != width || slot->ShownHeight != height) {
            status = VirtioGpuCmdSetScanout(device, output, image->ResourceId, 0U, 0U, width, height);
            if (status != OS_EOK) {
                return status;
            }
        }
        status = VirtioGpuCmdResourceFlush(device, image->ResourceId, 0U, 0U, width, height);
        if (status != OS_EOK) {
            return status;
        }
        slot->ActiveResourceId = image->ResourceId;
        slot->ShownImage = image;
        slot->ShownWidth = width;
        slot->ShownHeight = height;
        slot->DirtyCount = 0U;
    }

    status = device->ReadClock(&shownAt);
    if (status != OS_EOK) {
        WARNING_ONCE(virtio_gpu_clock, "virtio-gpu: reading clock after flush failed: %u", status);
        shownAt = 0U;
    }
    slot->PendingSequence = sequence;
    slot->ShownAt = shownAt;
    slot->ReportState = VirtioGpuReportPending;
    device->WakeWorker();
    return OS_EOK;
}

static oserr_t
__Apply(
    _In_ void*                        context,
    _In_ uint32_t                     output,
    _In_ const struct DisplayScanout* scanout,
    _In_ uint64_t                     sequence)
{
    struct VirtioGpuDevice* device = context;

    if (output >= device->OutputCount) {
        return OS_ENOENT;
    }
    if (scanout != NULL && scanout->ModeIndex >= device->Outputs[output].ModeCount) {
        return OS_ENOENT;
    }
    return __CommitList(device, output, scanout, sequence, true);
}

static oserr_t
__Present(
    _In_ void*                        context,
    _In_ uint32_t                     output,
    _In_ const struct DisplayScanout* scanout,
    _In_ uint64_t                     sequence)
{
    if (scanout == NULL) {
        return OS_EINVALPARAMS;
    }
    return __CommitList(context, output, scanout, sequence, false);
}

static void
__UpdateRows(
    _In_ void*    context,
    _In_ uint32_t output,
    _In_ uint32_t firstRow,
    _In_ uint32_t rowCount)
{
    struct VirtioGpuDevice* device = context;
    struct VirtioGpuOutput* slot;
    uint32_t                end;

    if (output >= device->OutputCount || rowCount == 0U) {
        return;
    }
    slot = &device->Outputs[output];
    end = firstRow + rowCount;
    if (slot->DirtyCount != 0U) {
        if (slot->DirtyFirst + slot->DirtyCount > end) {
            end = slot->DirtyFirst + slot->DirtyCount;
        }
        if (slot->DirtyFirst < firstRow) {
            firstRow = slot->DirtyFirst;
        }
    }
    slot->DirtyFirst = firstRow;
    slot->DirtyCount = end - firstRow;
    device->WakeWorker();
}

static oserr_t
__SetCursor(
    _In_ void*                       context,
    _In_ uint32_t                    output,
    _In_ const struct DisplayCursor* cursor)
{
    struct VirtioGpuDevice* device = context;
    struct VirtioGpuOutput* slot;
    struct VirtioGpuImage*  image;
    oserr_t                 status;

    if (output >= device->OutputCount) {
        return OS_ENOENT;
    }
    slot = &device->Outputs[output];

    if (cursor == NULL) {
        status = VirtioGpuCmdUpdateCursor(device, output, 0U, 0U, 0U, 0U, 0U);
        if (status != OS_EOK) {
            return status;
        }
        slot->CursorState = VirtioGpuCursorHidden;
        slot->CursorResourceId = 0U;
        slot->CursorHotX = 0U;
        slot->CursorHotY = 0U;
        return OS_EOK;
    }

    image = cursor->Storage;
    status = VirtioGpuCmdTransferToHost2d(
        device,
        image,
        0U,
        0U,
        cursor->Description->Width,
        cursor->Description->Height
    );
    if (status != OS_EOK) {
        return status;
    }

    status = VirtioGpuCmdUpdateCursor(
        device,
        output,
        image->ResourceId,
        (uint32_t)cursor->X,
        (uint32_t)cursor->Y,
        cursor->HotX,
        cursor->HotY
    );
    if (status != OS_EOK) {
        return status;
    }
    slot->CursorState = VirtioGpuCursorVisible;
    slot->CursorResourceId = image->ResourceId;
    slot->CursorHotX = cursor->HotX;
    slot->CursorHotY = cursor->HotY;
    return OS_EOK;
}

static oserr_t
__MoveCursor(
    _In_ void*    context,
    _In_ uint32_t output,
    _In_ int32_t  x,
    _In_ int32_t  y)
{
    struct VirtioGpuDevice* device = context;
    struct VirtioGpuOutput* slot;

    if (output >= device->OutputCount) {
        return OS_ENOENT;
    }
    slot = &device->Outputs[output];
    if (slot->CursorState != VirtioGpuCursorVisible) {
        return OS_EINVALPARAMS;
    }
    return VirtioGpuCmdMoveCursor(
        device,
        output,
        slot->CursorResourceId,
        (uint32_t)x,
        (uint32_t)y,
        slot->CursorHotX,
        slot->CursorHotY
    );
}

static const struct DisplayBackendOps g_backendOps = {
    .DescribeOutput = __DescribeOutput,
    .DescribeMode = __DescribeMode,
    .CreateImage = __CreateImage,
    .DestroyImage = __DestroyImage,
    .ShareImage = __ShareImage,
    .UnshareImage = __UnshareImage,
    .Apply = __Apply,
    .Present = __Present,
    .UpdateRows = __UpdateRows,
    .SetCursor = __SetCursor,
    .MoveCursor = __MoveCursor
};

oserr_t
VirtioGpuServiceStart(
    _InOut_ struct VirtioGpuDevice* device)
{
    struct DisplayDeviceInfo info = {
        .DeviceId = device->DeviceId,
        .DeviceGeneration = device->StartedAt != 0U ? device->StartedAt : 1ULL,
        .Backend = DisplayBackendVirtioGpu,
        .MaxSessions = DISPLAY_MAX_SESSIONS,
        .OutputCount = device->OutputCount,
        .MaxImagesPerSession = DISPLAY_MAX_IMAGES,
        .MaxImageBytes = VIRTIO_GPU_MAX_IMAGE_BYTES,
        .Formats = DISPLAY_KNOWN_FORMATS,
        .StrideAlignment = VIRTIO_GPU_STRIDE_ALIGNMENT
    };
    struct DisplayBackend backend = {
        .Ops = &g_backendOps,
        .RenderSources = NULL,
        .Device = device
    };
    struct DisplaySessionHandleOps handles = VirtioGpuSessionHandleCalls(device);
    oserr_t                        status;

    status = DisplayServiceCreate(
        &info,
        &backend,
        DisplayCapabilityControlCheck(),
        &handles,
        DisplayProtocolEvents(),
        &device->Display
    );
    if (status != OS_EOK) {
        ERROR("virtio-gpu %u: creating display service failed: %u", device->DeviceId, status);
        return status;
    }
    device->ServiceStep = VirtioGpuServiceCreated;

    status = DisplayProtocolAttach(device->Server, device->Display, device->Authenticate, device->ModuleLock);
    if (status != OS_EOK) {
        ERROR("virtio-gpu %u: attaching display contract failed: %u", device->DeviceId, status);
        return status;
    }
    device->ServiceStep = VirtioGpuServiceAttached;
    return OS_EOK;
}

oserr_t
VirtioGpuServiceStop(
    _InOut_ struct VirtioGpuDevice* device)
{
    oserr_t status;

    if (device->ServiceStep == VirtioGpuServiceAttached) {
        status = DisplayProtocolDetach(device->Server);
        if (status != OS_EOK) {
            ERROR("virtio-gpu %u: detaching display contract failed: %u", device->DeviceId, status);
            return status;
        }
        device->ServiceStep = VirtioGpuServiceCreated;
    }

    if (device->ServiceStep == VirtioGpuServiceCreated) {
        status = DisplayServiceDestroy(device->Display);
        if (status == OS_EBUSY) {
            return status;
        }
        if (status != OS_EOK) {
            ERROR("virtio-gpu %u: destroying display service failed: %u", device->DeviceId, status);
            return status;
        }
        device->Display = NULL;
        device->ServiceStep = VirtioGpuServiceNone;
    }
    return OS_EOK;
}

static void
__HandleConfigEvent(
    _InOut_ struct VirtioGpuDevice* device)
{
    VirtioGpuConfig_t config;
    uint64_t          deviceStatus = 0;
    oserr_t           status;

    status = VirtioPciRegionRead(
        &device->Transport.Regions[VIRTIO_PCI_CAP_COMMON_CFG - 1],
        offsetof(VirtioPciCommonConfiguration_t, DeviceStatus),
        sizeof(uint8_t),
        &deviceStatus
    );
    if (status != OS_EOK) {
        ERROR("virtio-gpu %u: reading device status failed: %u", device->DeviceId, status);
        return;
    }
    if ((deviceStatus & (VIRTIO_STATUS_DEVICE_NEEDS_RESET | VIRTIO_STATUS_FAILED)) != 0U) {
        ERROR("virtio-gpu %u: device reported fault status 0x%llx",
              device->DeviceId, (unsigned long long)deviceStatus);
        return;
    }

    status = VirtioGpuReadConfig(device, &config);
    if (status != OS_EOK) {
        ERROR("virtio-gpu %u: reading config events failed: %u", device->DeviceId, status);
        return;
    }
    if ((config.EventsRead & VIRTIO_GPU_EVENT_DISPLAY) != 0U) {
        // Acknowledge before querying so a change raised during the refresh is
        // not cleared unseen.
        status = VirtioGpuAckEvents(device, VIRTIO_GPU_EVENT_DISPLAY);
        if (status != OS_EOK) {
            ERROR("virtio-gpu %u: acknowledging display event failed: %u", device->DeviceId, status);
            return;
        }
        status = VirtioGpuRefreshOutputs(device, true);
        if (status != OS_EOK) {
            ERROR("virtio-gpu %u: refreshing outputs after hotplug failed: %u", device->DeviceId, status);
        }
    }
}

static void
__FlushDirtyRows(
    _InOut_ struct VirtioGpuDevice* device,
    _In_    uint32_t                outputIndex)
{
    struct VirtioGpuOutput* slot = &device->Outputs[outputIndex];
    uint32_t                firstRow;
    uint32_t                rowCount;
    oserr_t                 status;

    if (slot->DirtyCount == 0U || slot->ShownImage == NULL) {
        return;
    }

    firstRow = slot->DirtyFirst;
    rowCount = slot->DirtyCount;
    slot->DirtyCount = 0U;

    if (firstRow >= slot->ShownHeight) {
        return;
    }
    if (rowCount > slot->ShownHeight - firstRow) {
        rowCount = slot->ShownHeight - firstRow;
    }

    status = VirtioGpuCmdTransferToHost2d(
        device,
        slot->ShownImage,
        0U,
        firstRow,
        slot->ShownWidth,
        rowCount
    );
    if (status != OS_EOK) {
        WARNING_ONCE(virtio_gpu_dirty_transfer,
                     "virtio-gpu: dirty row transfer failed: %u", status);
        return;
    }
    status = VirtioGpuCmdResourceFlush(
        device,
        slot->ShownImage->ResourceId,
        0U,
        firstRow,
        slot->ShownWidth,
        rowCount
    );
    if (status != OS_EOK) {
        WARNING_ONCE(virtio_gpu_dirty_flush,
                     "virtio-gpu: dirty row flush failed: %u", status);
    }
}

void
VirtioGpuServiceStep(
    _InOut_ struct VirtioGpuDevice* device)
{
    struct VirtioGpuOutput* slot;
    uint64_t                sequence;
    uint64_t                shownAt;
    oserr_t                 status;
    uint32_t                i;

    if (device->Display == NULL) {
        return;
    }

    if (atomic_exchange(&device->ConfigEvent, 0) != 0) {
        __HandleConfigEvent(device);
    }

    for (i = 0; i < device->OutputCount; i++) {
        slot = &device->Outputs[i];
        if (slot->ReportState == VirtioGpuReportPending) {
            sequence = slot->PendingSequence;
            shownAt = slot->ShownAt;
            slot->ReportState = VirtioGpuReportNone;
            status = DisplayServiceListTaken(device->Display, i, sequence, shownAt);
            if (status != OS_EOK) {
                ERROR("virtio-gpu %u: reporting list %llu on output %u failed: %u",
                      device->DeviceId, (unsigned long long)sequence, i, status);
            }
        }
    }

    for (i = 0; i < device->OutputCount; i++) {
        __FlushDirtyRows(device, i);
    }

    status = DisplayServiceCollect(device->Display);
    if (status != OS_EOK) {
        WARNING_ONCE(virtio_gpu_collect, "virtio-gpu: deferred display cleanup failed: %u", status);
    }
}
