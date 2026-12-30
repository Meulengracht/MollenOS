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
 * VirtIO-GPU commands
 * - Configuration register access and synchronous controlq/cursorq submission
 *   for VirtIO 1.2 2D display and cursor operations.
 */

#define __need_static_assert
#include <os/syslog.h>
#include <stddef.h>
#include <string.h>

#include "device.h"

COMPILE_TIME_ASSERT(sizeof(VirtioGpuConfig_t) == 16);
COMPILE_TIME_ASSERT(sizeof(VirtioGpuCtrlHeader_t) == 24);
COMPILE_TIME_ASSERT(sizeof(VirtioGpuRect_t) == 16);
COMPILE_TIME_ASSERT(sizeof(VirtioGpuDisplayOne_t) == 24);
COMPILE_TIME_ASSERT(sizeof(VirtioGpuRespDisplayInfo_t) == 408);
COMPILE_TIME_ASSERT(sizeof(VirtioGpuGetEdid_t) == 32);
COMPILE_TIME_ASSERT(sizeof(VirtioGpuRespEdid_t) == 1056);
COMPILE_TIME_ASSERT(sizeof(VirtioGpuResourceCreate2d_t) == 40);
COMPILE_TIME_ASSERT(sizeof(VirtioGpuResourceUnref_t) == 32);
COMPILE_TIME_ASSERT(sizeof(VirtioGpuSetScanout_t) == 48);
COMPILE_TIME_ASSERT(sizeof(VirtioGpuResourceFlush_t) == 48);
COMPILE_TIME_ASSERT(sizeof(VirtioGpuTransferToHost2d_t) == 56);
COMPILE_TIME_ASSERT(sizeof(VirtioGpuResourceAttachBacking_t) == 32);
COMPILE_TIME_ASSERT(sizeof(VirtioGpuMemEntry_t) == 16);
COMPILE_TIME_ASSERT(sizeof(VirtioGpuResourceDetachBacking_t) == 32);
COMPILE_TIME_ASSERT(sizeof(VirtioGpuCursorPos_t) == 16);
COMPILE_TIME_ASSERT(sizeof(VirtioGpuUpdateCursor_t) == 56);

static oserr_t
__MapResponseStatus(
    _In_ uint32_t responseType,
    _In_ uint32_t expectedType)
{
    if (responseType == expectedType) {
        return OS_EOK;
    }
    switch (responseType) {
        case VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY:
            return OS_EOOM;
        case VIRTIO_GPU_RESP_ERR_INVALID_SCANOUT_ID:
        case VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID:
        case VIRTIO_GPU_RESP_ERR_INVALID_CONTEXT_ID:
        case VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER:
            return OS_EINVALPARAMS;
        default:
            return OS_EDEVFAULT;
    }
}

static oserr_t
__WaitCompletion(
    _In_  struct VirtioGpuDevice*  device,
    _In_  VirtioSplitQueue_t*      queue,
    _Out_ VirtioQueueCompletion_t* completionOut)
{
    uint64_t now = 0;
    uint64_t deadline = 0;
    oserr_t  status;

    status = device->ReadClock(&now);
    if (status != OS_EOK) {
        ERROR("virtio-gpu: reading clock for command timeout failed: %u", status);
        return status;
    }
    deadline = now + VIRTIO_GPU_CMD_TIMEOUT_NS;

    for (;;) {
        status = VirtioSplitQueuePoll(queue, completionOut);
        if (status == OS_EOK) {
            return OS_EOK;
        }
        if (status != OS_ENOENT) {
            ERROR("virtio-gpu: polling virtqueue failed: %u", status);
            return status;
        }

        status = device->ReadClock(&now);
        if (status != OS_EOK) {
            ERROR("virtio-gpu: reading clock while waiting for command failed: %u", status);
            return status;
        }
        if (now >= deadline) {
            ERROR("virtio-gpu: command timed out after %llu ms",
                  (unsigned long long)(VIRTIO_GPU_CMD_TIMEOUT_NS / NSEC_PER_MSEC));
            return OS_ETIMEOUT;
        }

        status = device->WaitQueue(device, deadline);
        if (status != OS_EOK && status != OS_ETIMEOUT) {
            ERROR("virtio-gpu: waiting for queue interrupt failed: %u", status);
            return status;
        }
    }
}

static oserr_t
__SendControl(
    _In_      struct VirtioGpuDevice* device,
    _In_      const void*             request,
    _In_      uint32_t                requestSize,
    _In_Opt_  struct DMABuffer*       extraBuffer,
    _In_      uint32_t                extraSize,
    _Out_Opt_ void*                   responseOut,
    _In_      uint32_t                responseSize,
    _In_      uint32_t                expectedType)
{
    const struct DMASegment* segments;
    const struct DMASegment* extraSegments;
    VirtioQueueBuffer_t      buffers[3];
    VirtioQueueCompletion_t  completion;
    VirtioGpuCtrlHeader_t*   header;
    uint32_t                 segmentCount = 0;
    uint32_t                 extraCount = 0;
    uint32_t                 bufferCount = 0;
    uint32_t                 responseOffset;
    uint8_t*                 controlData;
    uint64_t                 controlAddress;
    oserr_t                  status;

    if (device->ControlQueue == NULL || device->ControlBuffer == NULL) {
        return OS_EDEVFAULT;
    }

    // Align the response slice to 8 bytes so response structs are aligned.
    responseOffset = (requestSize + 7U) & ~7U;
    if (responseSize < sizeof(VirtioGpuCtrlHeader_t) ||
        responseOffset > VIRTIO_GPU_CONTROL_BUFFER_SIZE ||
        responseSize > VIRTIO_GPU_CONTROL_BUFFER_SIZE - responseOffset) {
        return OS_EINVALPARAMS;
    }

    segments = DMABufferSegments(device->ControlBuffer, &segmentCount);
    if (segments == NULL || segmentCount == 0 ||
        segments[0].Length < responseOffset + responseSize) {
        return OS_EDEVFAULT;
    }

    controlData = DMABufferData(device->ControlBuffer);
    controlAddress = segments[0].Address;
    memcpy(controlData, request, requestSize);
    memset(controlData + responseOffset, 0, responseSize);

    buffers[bufferCount].Address = controlAddress;
    buffers[bufferCount].Length = requestSize;
    buffers[bufferCount].Flags = 0;
    bufferCount++;

    if (extraBuffer != NULL && extraSize != 0) {
        extraSegments = DMABufferSegments(extraBuffer, &extraCount);
        if (extraSegments == NULL || extraCount == 0 || extraSegments[0].Length < extraSize) {
            return OS_EDEVFAULT;
        }
        buffers[bufferCount].Address = extraSegments[0].Address;
        buffers[bufferCount].Length = extraSize;
        buffers[bufferCount].Flags = 0;
        bufferCount++;
    }

    buffers[bufferCount].Address = controlAddress + responseOffset;
    buffers[bufferCount].Length = responseSize;
    buffers[bufferCount].Flags = VIRTIO_SPLIT_DESC_F_WRITE;
    bufferCount++;

    status = VirtioSplitQueueSubmit(device->ControlQueue, buffers, (uint16_t)bufferCount, device, NULL);
    if (status != OS_EOK) {
        ERROR("virtio-gpu: submitting control command failed: %u", status);
        return status;
    }

    status = __WaitCompletion(device, device->ControlQueue, &completion);
    if (status != OS_EOK) {
        return status;
    }

    header = (VirtioGpuCtrlHeader_t*)(controlData + responseOffset);
    status = __MapResponseStatus(header->Type, expectedType);
    if (status != OS_EOK) {
        ERROR("virtio-gpu: command returned unexpected response 0x%x (expected 0x%x)",
              header->Type, expectedType);
        return status;
    }

    if (responseOut != NULL) {
        memcpy(responseOut, controlData + responseOffset, responseSize);
    }
    return OS_EOK;
}

static oserr_t
__SendCursor(
    _In_ struct VirtioGpuDevice*      device,
    _In_ const VirtioGpuUpdateCursor_t* command)
{
    const struct DMASegment* segments;
    VirtioQueueBuffer_t      buffer;
    VirtioQueueCompletion_t  completion;
    uint32_t                 segmentCount = 0;
    uint8_t*                 cursorData;
    oserr_t                  status;

    if (device->CursorQueue == NULL || device->CursorBuffer == NULL) {
        return OS_EDEVFAULT;
    }

    segments = DMABufferSegments(device->CursorBuffer, &segmentCount);
    if (segments == NULL || segmentCount == 0 ||
        segments[0].Length < sizeof(*command)) {
        return OS_EDEVFAULT;
    }

    cursorData = DMABufferData(device->CursorBuffer);
    memcpy(cursorData, command, sizeof(*command));

    // VirtIO 1.2 cursor commands use a single read-only descriptor with no
    // response buffer.
    buffer.Address = segments[0].Address;
    buffer.Length = (uint32_t)sizeof(*command);
    buffer.Flags = 0;

    status = VirtioSplitQueueSubmit(device->CursorQueue, &buffer, 1U, device, NULL);
    if (status != OS_EOK) {
        ERROR("virtio-gpu: submitting cursor command failed: %u", status);
        return status;
    }

    return __WaitCompletion(device, device->CursorQueue, &completion);
}

oserr_t
VirtioGpuReadConfig(
    _In_  struct VirtioGpuDevice* device,
    _Out_ VirtioGpuConfig_t*      configOut)
{
    const VirtioPciRegion_t* region = &device->Transport.Regions[VIRTIO_PCI_CAP_DEVICE_CFG - 1];
    uint64_t                 value = 0;
    oserr_t                  status;

    memset(configOut, 0, sizeof(*configOut));
    status = VirtioPciRegionRead(region, offsetof(VirtioGpuConfig_t, EventsRead), sizeof(uint32_t), &value);
    if (status != OS_EOK) {
        return status;
    }
    configOut->EventsRead = (uint32_t)value;

    status = VirtioPciRegionRead(region, offsetof(VirtioGpuConfig_t, NumScanouts), sizeof(uint32_t), &value);
    if (status != OS_EOK) {
        return status;
    }
    configOut->NumScanouts = (uint32_t)value;

    status = VirtioPciRegionRead(region, offsetof(VirtioGpuConfig_t, NumCapsets), sizeof(uint32_t), &value);
    if (status != OS_EOK) {
        return status;
    }
    configOut->NumCapsets = (uint32_t)value;
    return OS_EOK;
}

oserr_t
VirtioGpuAckEvents(
    _In_ struct VirtioGpuDevice* device,
    _In_ uint32_t                events)
{
    const VirtioPciRegion_t* region = &device->Transport.Regions[VIRTIO_PCI_CAP_DEVICE_CFG - 1];

    return VirtioPciRegionWrite(region, offsetof(VirtioGpuConfig_t, EventsClear), events, sizeof(uint32_t));
}

oserr_t
VirtioGpuCmdGetDisplayInfo(
    _In_  struct VirtioGpuDevice*     device,
    _Out_ VirtioGpuRespDisplayInfo_t* infoOut)
{
    VirtioGpuCtrlHeader_t request = {
        .Type = VIRTIO_GPU_CMD_GET_DISPLAY_INFO
    };

    return __SendControl(
        device,
        &request,
        sizeof(request),
        NULL,
        0,
        infoOut,
        sizeof(*infoOut),
        VIRTIO_GPU_RESP_OK_DISPLAY_INFO
    );
}

oserr_t
VirtioGpuCmdGetEdid(
    _In_  struct VirtioGpuDevice* device,
    _In_  uint32_t                scanout,
    _Out_ VirtioGpuRespEdid_t*    edidOut)
{
    VirtioGpuGetEdid_t request = {
        .Header = { .Type = VIRTIO_GPU_CMD_GET_EDID },
        .Scanout = scanout
    };

    return __SendControl(
        device,
        &request,
        sizeof(request),
        NULL,
        0,
        edidOut,
        sizeof(*edidOut),
        VIRTIO_GPU_RESP_OK_EDID
    );
}

oserr_t
VirtioGpuCmdResourceCreate2d(
    _In_ struct VirtioGpuDevice* device,
    _In_ uint32_t                resourceId,
    _In_ uint32_t                format,
    _In_ uint32_t                width,
    _In_ uint32_t                height)
{
    VirtioGpuResourceCreate2d_t request = {
        .Header = { .Type = VIRTIO_GPU_CMD_RESOURCE_CREATE_2D },
        .ResourceId = resourceId,
        .Format = format,
        .Width = width,
        .Height = height
    };

    return __SendControl(
        device,
        &request,
        sizeof(request),
        NULL,
        0,
        NULL,
        sizeof(VirtioGpuCtrlHeader_t),
        VIRTIO_GPU_RESP_OK_NODATA
    );
}

oserr_t
VirtioGpuCmdResourceAttachBacking(
    _In_ struct VirtioGpuDevice*  device,
    _In_ uint32_t                 resourceId,
    _In_ const struct DMASegment* segments,
    _In_ uint32_t                 segmentCount)
{
    VirtioGpuResourceAttachBacking_t request = {
        .Header = { .Type = VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING },
        .ResourceId = resourceId,
        .EntryCount = segmentCount
    };
    struct DMARequirements           requirements = { 0 };
    struct DMABuffer*                entriesBuffer = NULL;
    VirtioGpuMemEntry_t*             entries;
    size_t                           entriesBytes;
    uint32_t                         i;
    oserr_t                          status;
    oserr_t                          freeStatus;

    if (segments == NULL || segmentCount == 0 ||
        segmentCount > (VIRTIO_GPU_MAX_IMAGE_BYTES / 4096U)) {
        return OS_EINVALPARAMS;
    }

    entriesBytes = (size_t)segmentCount * sizeof(VirtioGpuMemEntry_t);
    requirements.Length = entriesBytes;
    requirements.Alignment = 16U;
    requirements.Contiguous = true;

    status = DMAAllocate(device->Transport.DmaContext, &requirements, &entriesBuffer);
    if (status != OS_EOK) {
        ERROR("virtio-gpu: allocating backing entry table (%zu bytes) failed: %u", entriesBytes, status);
        return status;
    }

    entries = DMABufferData(entriesBuffer);
    for (i = 0; i < segmentCount; i++) {
        if (segments[i].Length > UINT32_MAX) {
            freeStatus = DMAFree(&entriesBuffer);
            if (freeStatus != OS_EOK) {
                ERROR("virtio-gpu: freeing backing entry table failed: %u", freeStatus);
            }
            return OS_EINVALPARAMS;
        }
        entries[i].Address = segments[i].Address;
        entries[i].Length = (uint32_t)segments[i].Length;
        entries[i].Padding = 0;
    }

    status = __SendControl(
        device,
        &request,
        sizeof(request),
        entriesBuffer,
        (uint32_t)entriesBytes,
        NULL,
        sizeof(VirtioGpuCtrlHeader_t),
        VIRTIO_GPU_RESP_OK_NODATA
    );

    freeStatus = DMAFree(&entriesBuffer);
    if (freeStatus != OS_EOK) {
        ERROR("virtio-gpu: freeing backing entry table failed: %u", freeStatus);
    }
    return status;
}

oserr_t
VirtioGpuCmdResourceDetachBacking(
    _In_ struct VirtioGpuDevice* device,
    _In_ uint32_t                resourceId)
{
    VirtioGpuResourceDetachBacking_t request = {
        .Header = { .Type = VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING },
        .ResourceId = resourceId
    };

    return __SendControl(
        device,
        &request,
        sizeof(request),
        NULL,
        0,
        NULL,
        sizeof(VirtioGpuCtrlHeader_t),
        VIRTIO_GPU_RESP_OK_NODATA
    );
}

oserr_t
VirtioGpuCmdResourceUnref(
    _In_ struct VirtioGpuDevice* device,
    _In_ uint32_t                resourceId)
{
    VirtioGpuResourceUnref_t request = {
        .Header = { .Type = VIRTIO_GPU_CMD_RESOURCE_UNREF },
        .ResourceId = resourceId
    };

    return __SendControl(
        device,
        &request,
        sizeof(request),
        NULL,
        0,
        NULL,
        sizeof(VirtioGpuCtrlHeader_t),
        VIRTIO_GPU_RESP_OK_NODATA
    );
}

oserr_t
VirtioGpuCmdTransferToHost2d(
    _In_ struct VirtioGpuDevice* device,
    _In_ struct VirtioGpuImage*  image,
    _In_ uint32_t                x,
    _In_ uint32_t                y,
    _In_ uint32_t                width,
    _In_ uint32_t                height)
{
    VirtioGpuTransferToHost2d_t request = {
        .Header = { .Type = VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D },
        .Rect = {
            .X = x,
            .Y = y,
            .Width = width,
            .Height = height
        },
        .Offset = image->Offset + (uint64_t)y * image->Stride + (uint64_t)x * DISPLAY_BYTES_PER_PIXEL,
        .ResourceId = image->ResourceId
    };
    struct DMAUse               use = { 0 };
    oserr_t                     status;
    oserr_t                     endStatus;

    status = DMABeginUse(image->Mapping, &use, SHMWaitNonBlocking, NULL);
    if (status != OS_EOK) {
        return status;
    }

    status = __SendControl(
        device,
        &request,
        sizeof(request),
        NULL,
        0,
        NULL,
        sizeof(VirtioGpuCtrlHeader_t),
        VIRTIO_GPU_RESP_OK_NODATA
    );

    endStatus = DMAEndUse(&use);
    if (endStatus != OS_EOK) {
        ERROR("virtio-gpu: DMAEndUse after transfer failed: %u", endStatus);
        if (status == OS_EOK) {
            status = endStatus;
        }
    }
    return status;
}

oserr_t
VirtioGpuCmdSetScanout(
    _In_ struct VirtioGpuDevice* device,
    _In_ uint32_t                scanoutId,
    _In_ uint32_t                resourceId,
    _In_ uint32_t                x,
    _In_ uint32_t                y,
    _In_ uint32_t                width,
    _In_ uint32_t                height)
{
    VirtioGpuSetScanout_t request = {
        .Header = { .Type = VIRTIO_GPU_CMD_SET_SCANOUT },
        .Rect = {
            .X = x,
            .Y = y,
            .Width = width,
            .Height = height
        },
        .ScanoutId = scanoutId,
        .ResourceId = resourceId
    };

    return __SendControl(
        device,
        &request,
        sizeof(request),
        NULL,
        0,
        NULL,
        sizeof(VirtioGpuCtrlHeader_t),
        VIRTIO_GPU_RESP_OK_NODATA
    );
}

oserr_t
VirtioGpuCmdResourceFlush(
    _In_ struct VirtioGpuDevice* device,
    _In_ uint32_t                resourceId,
    _In_ uint32_t                x,
    _In_ uint32_t                y,
    _In_ uint32_t                width,
    _In_ uint32_t                height)
{
    VirtioGpuResourceFlush_t request = {
        .Header = { .Type = VIRTIO_GPU_CMD_RESOURCE_FLUSH },
        .Rect = {
            .X = x,
            .Y = y,
            .Width = width,
            .Height = height
        },
        .ResourceId = resourceId
    };

    return __SendControl(
        device,
        &request,
        sizeof(request),
        NULL,
        0,
        NULL,
        sizeof(VirtioGpuCtrlHeader_t),
        VIRTIO_GPU_RESP_OK_NODATA
    );
}

oserr_t
VirtioGpuCmdUpdateCursor(
    _In_ struct VirtioGpuDevice* device,
    _In_ uint32_t                scanoutId,
    _In_ uint32_t                resourceId,
    _In_ uint32_t                x,
    _In_ uint32_t                y,
    _In_ uint32_t                hotX,
    _In_ uint32_t                hotY)
{
    VirtioGpuUpdateCursor_t request = {
        .Header = { .Type = VIRTIO_GPU_CMD_UPDATE_CURSOR },
        .Position = {
            .ScanoutId = scanoutId,
            .X = x,
            .Y = y
        },
        .ResourceId = resourceId,
        .HotX = hotX,
        .HotY = hotY
    };

    return __SendCursor(device, &request);
}

oserr_t
VirtioGpuCmdMoveCursor(
    _In_ struct VirtioGpuDevice* device,
    _In_ uint32_t                scanoutId,
    _In_ uint32_t                resourceId,
    _In_ uint32_t                x,
    _In_ uint32_t                y,
    _In_ uint32_t                hotX,
    _In_ uint32_t                hotY)
{
    VirtioGpuUpdateCursor_t request = {
        .Header = { .Type = VIRTIO_GPU_CMD_MOVE_CURSOR },
        .Position = {
            .ScanoutId = scanoutId,
            .X = x,
            .Y = y
        },
        .ResourceId = resourceId,
        .HotX = hotX,
        .HotY = hotY
    };

    return __SendCursor(device, &request);
}
