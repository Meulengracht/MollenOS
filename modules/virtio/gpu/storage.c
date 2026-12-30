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
 * VirtIO-GPU image storage
 * - Allocates SHM-backed 2D images, maps them persistently into the device DMA
 *   context (allowing scattered segments), creates and attaches host 2D
 *   resources, and manages client and shared grant tokens.
 */

#include <os/grants.h>
#include <os/memory.h>
#include <os/shm.h>
#include <os/syslog.h>
#include <stdlib.h>

#include "device.h"

static oserr_t
__CreateToken(
    _In_  const struct VirtioGpuImage* image,
    _In_  GrantTokenTargetType_t       targetType,
    _In_  uuid_t                       target,
    _Out_ GrantToken_t*                tokenOut)
{
    GrantTokenOptions_t options = {
        .ResourceType = GrantTokenResourceTypeSHM,
        .TargetType = targetType,
        .TargetGlobalHandleID = target,
        .Scope = GrantTokenScopeRead | GrantTokenScopeWrite,
        .Data.SHM.Offset = 0U,
        .Data.SHM.Length = (uint32_t)image->Size,
        .Flags = 0U
    };
    GrantToken_t token;
    oserr_t      status;

    status = OSGrantTokenCreate(image->ShmHandle.ID, &options, &token);
    if (status != OS_EOK) {
        ERROR("virtio-gpu: creating grant token for %llu bytes (shm %u) failed: %u",
              (unsigned long long)image->Size, image->ShmHandle.ID, status);
        return status;
    }
    *tokenOut = token;
    return OS_EOK;
}

static oserr_t
__RevokeToken(
    _In_ const GrantToken_t* token)
{
    oserr_t status;

    status = OSGrantTokenRevoke(token->ControlHandleID);
    if (status != OS_EOK) {
        ERROR("virtio-gpu: revoking grant token %u failed: %u", token->ControlHandleID, status);
    }
    return status;
}

static uint32_t
__FormatToVirtio(
    _In_ enum DisplayFormat format)
{
    if (format == DisplayFormatArgb8888) {
        return VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM;
    }
    return VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM;
}

static uint32_t
__AllocateResourceId(
    _InOut_ struct VirtioGpuDevice* device)
{
    device->NextResourceId++;
    if (device->NextResourceId == 0) {
        device->NextResourceId = 1U;
    }
    return device->NextResourceId;
}

oserr_t
VirtioGpuStorageCreate(
    _In_  struct VirtioGpuDevice*               device,
    _In_  const struct DisplayImageDescription* description,
    _In_  uint64_t                              size,
    _In_  uint64_t                              receiver,
    _Out_ struct DisplayImageStorage*           storageOut)
{
    const struct DMASegment* segments;
    struct VirtioGpuImage*   image;
    uint32_t                 segmentCount = 0;
    size_t                   pageSize;
    uint64_t                 alignedSize;
    oserr_t                  status;
    oserr_t                  undoStatus;

    if (device == NULL || description == NULL || storageOut == NULL ||
        size == 0 || size > VIRTIO_GPU_MAX_IMAGE_BYTES) {
        return OS_EINVALPARAMS;
    }
    if (receiver == UUID_INVALID || receiver > UINT32_MAX) {
        ERROR("virtio-gpu: invalid image receiver %llu", (unsigned long long)receiver);
        return OS_EPERMISSIONS;
    }
    if ((description->Stride % DISPLAY_BYTES_PER_PIXEL) != 0) {
        return OS_EINVALPARAMS;
    }

    pageSize = MemoryPageSize();
    alignedSize = ((size + pageSize - 1U) / pageSize) * pageSize;
    if (alignedSize == 0 || alignedSize > UINT32_MAX || alignedSize > VIRTIO_GPU_MAX_IMAGE_BYTES) {
        return OS_EINVALPARAMS;
    }

    image = calloc(1, sizeof(*image));
    if (image == NULL) {
        ERROR("virtio-gpu: no memory for image record");
        return OS_EOOM;
    }
    image->ShmHandle.ID = UUID_INVALID;
    image->ResourceWidth = description->Stride / DISPLAY_BYTES_PER_PIXEL;
    image->Height = description->Height;
    image->Stride = description->Stride;
    image->Offset = description->Offset;
    image->Size = alignedSize;
    image->State = VirtioGpuImageLive;

    status = DMACreateStorage(device->Transport.DmaContext, (size_t)alignedSize, &image->ShmHandle);
    if (status != OS_EOK) {
        ERROR("virtio-gpu: DMACreateStorage(%llu) failed: %u", (unsigned long long)alignedSize, status);
        free(image);
        return status;
    }

    status = DMAMapSHMPersistent(
        device->Transport.DmaContext,
        &image->ShmHandle,
        0U,
        (size_t)alignedSize,
        DMAToDevice,
        NULL,
        &image->Mapping
    );
    if (status != OS_EOK) {
        ERROR("virtio-gpu: DMAMapSHMPersistent(%llu) failed: %u", (unsigned long long)alignedSize, status);
        undoStatus = SHMRelease(&image->ShmHandle);
        if (undoStatus != OS_EOK) {
            ERROR("virtio-gpu: releasing SHM after map failure failed: %u", undoStatus);
        }
        free(image);
        return status;
    }

    segments = DMAMappingSegments(image->Mapping, &segmentCount);
    if (segments == NULL || segmentCount == 0) {
        ERROR("virtio-gpu: persistent mapping returned no segments");
        status = OS_EDEVFAULT;
        goto rollbackMap;
    }

    image->ResourceId = __AllocateResourceId(device);
    status = VirtioGpuCmdResourceCreate2d(
        device,
        image->ResourceId,
        __FormatToVirtio(description->Format),
        image->ResourceWidth,
        image->Height
    );
    if (status != OS_EOK) {
        ERROR("virtio-gpu: RESOURCE_CREATE_2D(%u) failed: %u", image->ResourceId, status);
        goto rollbackMap;
    }

    status = VirtioGpuCmdResourceAttachBacking(device, image->ResourceId, segments, segmentCount);
    if (status != OS_EOK) {
        ERROR("virtio-gpu: RESOURCE_ATTACH_BACKING(%u) failed: %u", image->ResourceId, status);
        goto rollbackResource;
    }

    status = __CreateToken(image, GrantTokenTargetTypeSpecific, (uuid_t)receiver, &image->Token);
    if (status != OS_EOK) {
        goto rollbackBacking;
    }

    storageOut->Storage = image;
    storageOut->Token = image->Token;
    storageOut->Size = image->Size;
    return OS_EOK;

rollbackBacking:
    undoStatus = VirtioGpuCmdResourceDetachBacking(device, image->ResourceId);
    if (undoStatus != OS_EOK) {
        ERROR("virtio-gpu: rollback detach backing(%u) failed: %u", image->ResourceId, undoStatus);
    }
rollbackResource:
    undoStatus = VirtioGpuCmdResourceUnref(device, image->ResourceId);
    if (undoStatus != OS_EOK) {
        ERROR("virtio-gpu: rollback resource unref(%u) failed: %u", image->ResourceId, undoStatus);
    }
rollbackMap:
    undoStatus = DMAUnmap(&image->Mapping);
    if (undoStatus != OS_EOK) {
        ERROR("virtio-gpu: rollback DMAUnmap failed: %u", undoStatus);
    }
    undoStatus = SHMRelease(&image->ShmHandle);
    if (undoStatus != OS_EOK) {
        ERROR("virtio-gpu: rollback SHMRelease failed: %u", undoStatus);
    }
    free(image);
    return status;
}

oserr_t
VirtioGpuStorageDestroy(
    _In_    struct VirtioGpuDevice* device,
    _InOut_ struct VirtioGpuImage*  image)
{
    oserr_t status;

    if (device == NULL || image == NULL) {
        return OS_EINVALPARAMS;
    }

    if (image->State < VirtioGpuImageTokenRevoked) {
        status = __RevokeToken(&image->Token);
        if (status != OS_EOK) {
            return status;
        }
        image->State = VirtioGpuImageTokenRevoked;
    }

    if (image->State < VirtioGpuImageBackingDetached) {
        status = VirtioGpuCmdResourceDetachBacking(device, image->ResourceId);
        if (status != OS_EOK) {
            ERROR("virtio-gpu: RESOURCE_DETACH_BACKING(%u) failed: %u", image->ResourceId, status);
            return status;
        }
        image->State = VirtioGpuImageBackingDetached;
    }

    if (image->State < VirtioGpuImageResourceUnrefed) {
        status = VirtioGpuCmdResourceUnref(device, image->ResourceId);
        if (status != OS_EOK) {
            ERROR("virtio-gpu: RESOURCE_UNREF(%u) failed: %u", image->ResourceId, status);
            return status;
        }
        image->State = VirtioGpuImageResourceUnrefed;
    }

    if (image->State < VirtioGpuImageUnmapped) {
        status = DMAUnmap(&image->Mapping);
        if (status != OS_EOK) {
            ERROR("virtio-gpu: DMAUnmap failed: %u", status);
            return status;
        }
        image->State = VirtioGpuImageUnmapped;
    }

    if (image->State < VirtioGpuImageReleased) {
        status = SHMRelease(&image->ShmHandle);
        if (status != OS_EOK) {
            ERROR("virtio-gpu: SHMRelease failed: %u", status);
            return status;
        }
        image->State = VirtioGpuImageReleased;
    }

    free(image);
    return OS_EOK;
}

oserr_t
VirtioGpuStorageShare(
    _In_  const struct VirtioGpuImage* image,
    _Out_ GrantToken_t*                tokenOut)
{
    if (image == NULL || tokenOut == NULL || image->State != VirtioGpuImageLive) {
        return OS_EINVALPARAMS;
    }
    // Receiver Any during bring-up, matching fb-display and bcm-display.
    return __CreateToken(image, GrantTokenTargetTypeAny, UUID_INVALID, tokenOut);
}

oserr_t
VirtioGpuStorageUnshare(
    _In_ const GrantToken_t* token)
{
    if (token == NULL) {
        return OS_EINVALPARAMS;
    }
    return __RevokeToken(token);
}
