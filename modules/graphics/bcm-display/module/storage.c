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
 * bcm-display scanout image allocation and lifetime management.
 * Behind an IOMMU (Pi 5 iommu4), images use ordinary SHM pages mapped into a
 * single contiguous device address range with DMAMapSHMPersistent. On direct
 * DMA platforms (Pi 4), images use DMAAllocate from the reserved device pool.
 * Each image has the client's grant token, and may get a second, shared token
 * for the graphics service (share_image). display-common keeps the shared
 * token and revokes it before it asks for the storage to be freed.
 */

#include <ddk/dma/dma.h>
#include <os/syslog.h>
#include <os/grants.h>
#include <os/shm.h>
#include <stdlib.h>

#include "device.h"

static uint64_t
__AlignUpPage(
    _In_ uint64_t size)
{
    uint64_t mask = (uint64_t)BCM_DISPLAY_PAGE_SIZE - 1ULL;

    return (size + mask) & ~mask;
}

oserr_t
BcmDisplayStorageSelectBacking(
    _In_  struct DMAContext*           dma,
    _Out_ enum BcmDisplayImageBacking* backingOut)
{
    uint32_t flags = 0;
    oserr_t  status;

    if (dma == NULL || backingOut == NULL) {
        return OS_EINVALPARAMS;
    }

    status = DMAContextGetFlags(dma, &flags);
    if (status != OS_EOK) {
        ERROR("bcm-display: DMAContextGetFlags failed: %u", status);
        return status;
    }

    if ((flags & DMA_CONTEXT_TRANSLATED) != 0) {
        *backingOut = BcmDisplayBackingScattered;
    } else {
        *backingOut = BcmDisplayBackingContiguous;
    }
    return OS_EOK;
}

static oserr_t
__AllocateScattered(
    _In_    struct DMAContext*      dma,
    _In_    uint64_t                alignedSize,
    _InOut_ struct BcmDisplayImage* image,
    _Out_   uuid_t*                 storageIdOut)
{
    struct DMAMapRequirements requirements = {
        .AddressAlignment = BCM_DISPLAY_PAGE_SIZE,
        .LengthAlignment = BCM_DISPLAY_PAGE_SIZE
    };
    const struct DMASegment* segments;
    uint32_t                 segmentCount = 0;
    oserr_t                  status;
    oserr_t                  undoStatus;

    status = DMACreateStorage(dma, (size_t)alignedSize, &image->ShmHandle);
    if (status != OS_EOK) {
        ERROR("bcm-display: DMACreateStorage(%llu) failed: %u",
              (unsigned long long)alignedSize, status);
        return status;
    }

    status = DMAMapSHMPersistent(
        dma,
        &image->ShmHandle,
        0U,
        (size_t)alignedSize,
        DMAToDevice,
        &requirements,
        &image->Mapping
    );
    if (status != OS_EOK) {
        ERROR("bcm-display: DMAMapSHMPersistent(%llu) failed: %u",
              (unsigned long long)alignedSize, status);
        undoStatus = SHMRelease(&image->ShmHandle);
        if (undoStatus != OS_EOK) {
            ERROR("bcm-display: releasing SHM handle after map failure failed: %u", undoStatus);
        }
        return status;
    }

    segments = DMAMappingSegments(image->Mapping, &segmentCount);
    if (segments == NULL || segmentCount != 1U || segments[0].Length < alignedSize) {
        ERROR("bcm-display: persistent mapping produced invalid segments (count=%u)", segmentCount);
        undoStatus = DMAUnmap(&image->Mapping);
        if (undoStatus != OS_EOK) {
            ERROR("bcm-display: unmapping SHM after invalid segment list failed: %u", undoStatus);
        }
        undoStatus = SHMRelease(&image->ShmHandle);
        if (undoStatus != OS_EOK) {
            ERROR("bcm-display: releasing SHM after invalid segment list failed: %u", undoStatus);
        }
        return OS_ENOTSUPPORTED;
    }

    image->DeviceAddress = segments[0].Address;
    image->Size = alignedSize;
    *storageIdOut = image->ShmHandle.ID;
    return OS_EOK;
}

static oserr_t
__AllocateContiguous(
    _In_    struct DMAContext*      dma,
    _In_    uint64_t                alignedSize,
    _InOut_ struct BcmDisplayImage* image,
    _Out_   uuid_t*                 storageIdOut)
{
    struct DMARequirements requirements = {
        .Length = (size_t)alignedSize,
        .Alignment = BCM_DISPLAY_PAGE_SIZE,
        .Boundary = 0U,
        .Contiguous = true
    };
    const struct DMASegment* segments;
    uint32_t                 segmentCount = 0;
    size_t                   actualSize;
    oserr_t                  status;
    oserr_t                  undoStatus;

    status = DMAAllocate(dma, &requirements, &image->Buffer);
    if (status != OS_EOK) {
        ERROR("bcm-display: DMAAllocate(%llu) failed: %u",
              (unsigned long long)alignedSize, status);
        return status;
    }

    segments = DMABufferSegments(image->Buffer, &segmentCount);
    actualSize = DMABufferSize(image->Buffer);
    if (segments == NULL || segmentCount != 1U || actualSize < alignedSize ||
        segments[0].Length < alignedSize) {
        ERROR("bcm-display: contiguous buffer produced invalid segments (count=%u, size=%zu)",
              segmentCount, actualSize);
        undoStatus = DMAFree(&image->Buffer);
        if (undoStatus != OS_EOK) {
            ERROR("bcm-display: freeing DMA buffer after invalid segment list failed: %u", undoStatus);
        }
        return OS_ENOTSUPPORTED;
    }

    image->DeviceAddress = segments[0].Address;
    image->Size = (uint64_t)actualSize;
    *storageIdOut = DMABufferStorageId(image->Buffer);
    return OS_EOK;
}

static oserr_t
__ReleaseMemory(
    _InOut_ struct BcmDisplayImage* image)
{
    oserr_t status;

    if (image->Backing == BcmDisplayBackingScattered) {
        if (image->ReleaseStep < BcmDisplayImageMappingRemoved) {
            if (image->Mapping != NULL) {
                status = DMAUnmap(&image->Mapping);
                if (status != OS_EOK) {
                    ERROR("bcm-display: DMAUnmap failed: %u", status);
                    return status;
                }
            }
            image->ReleaseStep = BcmDisplayImageMappingRemoved;
        }
        if (image->ReleaseStep < BcmDisplayImageMemoryReleased) {
            status = SHMRelease(&image->ShmHandle);
            if (status != OS_EOK) {
                ERROR("bcm-display: SHMRelease failed: %u", status);
                return status;
            }
            image->ReleaseStep = BcmDisplayImageMemoryReleased;
        }
    } else {
        if (image->ReleaseStep < BcmDisplayImageMemoryReleased) {
            if (image->Buffer != NULL) {
                status = DMAFree(&image->Buffer);
                if (status != OS_EOK) {
                    ERROR("bcm-display: DMAFree failed: %u", status);
                    return status;
                }
            }
            image->ReleaseStep = BcmDisplayImageMemoryReleased;
        }
    }
    return OS_EOK;
}

oserr_t
BcmDisplayStorageCreate(
    _In_  struct DMAContext*          dma,
    _In_  enum BcmDisplayImageBacking backing,
    _In_  uint64_t                    size,
    _In_  uint64_t                    receiver,
    _Out_ struct DisplayImageStorage* storageOut)
{
    struct BcmDisplayImage* image;
    GrantTokenOptions_t     options;
    GrantToken_t            token;
    uint64_t                alignedSize;
    uuid_t                  storageId = UUID_INVALID;
    oserr_t                 status;
    oserr_t                 undoStatus;

    if (dma == NULL || storageOut == NULL || size == 0 || size > BCM_DISPLAY_MAX_IMAGE_BYTES) {
        return OS_EINVALPARAMS;
    }
    if (backing != BcmDisplayBackingScattered && backing != BcmDisplayBackingContiguous) {
        return OS_EINVALPARAMS;
    }
    if (receiver == UUID_INVALID || receiver > UINT32_MAX) {
        return OS_EPERMISSIONS;
    }

    alignedSize = __AlignUpPage(size);
    if (alignedSize == 0 || alignedSize > UINT32_MAX || alignedSize > BCM_DISPLAY_MAX_IMAGE_BYTES) {
        return OS_EINVALPARAMS;
    }

    image = calloc(1, sizeof(*image));
    if (image == NULL) {
        return OS_EOOM;
    }
    image->Backing = backing;
    image->ReleaseStep = BcmDisplayImageLive;
    image->ShmHandle.ID = UUID_INVALID;

    if (backing == BcmDisplayBackingScattered) {
        status = __AllocateScattered(dma, alignedSize, image, &storageId);
    } else {
        status = __AllocateContiguous(dma, alignedSize, image, &storageId);
    }
    if (status != OS_EOK) {
        free(image);
        return status;
    }

    options = (GrantTokenOptions_t) {
        .ResourceType = GrantTokenResourceTypeSHM,
        .TargetType = GrantTokenTargetTypeSpecific,
        .TargetGlobalHandleID = (uuid_t)receiver,
        .Scope = GrantTokenScopeRead | GrantTokenScopeWrite,
        .Data.SHM.Offset = 0U,
        .Data.SHM.Length = (uint32_t)image->Size,
        .Flags = 0U
    };

    // OSGrantTokenCreate may write partial bytes before failing. Copy into
    // image only after it succeeds.
    status = OSGrantTokenCreate(storageId, &options, &token);
    if (status != OS_EOK) {
        ERROR("bcm-display: OSGrantTokenCreate failed: %u", status);
        image->ReleaseStep = BcmDisplayImageTokenRevoked;
        undoStatus = __ReleaseMemory(image);
        if (undoStatus != OS_EOK) {
            ERROR("bcm-display: rolling back image memory after token failure failed: %u", undoStatus);
        } else {
            free(image);
        }
        return status;
    }

    image->Token = token;
    storageOut->Storage = image;
    storageOut->Token = token;
    storageOut->Size = image->Size;
    return OS_EOK;
}

oserr_t
BcmDisplayStorageDestroy(
    _In_ struct BcmDisplayImage* image)
{
    oserr_t status;

    if (image == NULL) {
        return OS_EINVALPARAMS;
    }

    if (image->ReleaseStep < BcmDisplayImageTokenRevoked) {
        status = OSGrantTokenRevoke(image->Token.ControlHandleID);
        if (status != OS_EOK) {
            ERROR("bcm-display: OSGrantTokenRevoke failed: %u", status);
            return status;
        }
        image->ReleaseStep = BcmDisplayImageTokenRevoked;
    }

    status = __ReleaseMemory(image);
    if (status != OS_EOK) {
        return status;
    }

    free(image);
    return OS_EOK;
}

/**
 * @brief The SHM storage ID of an image: the handle of the SHM pages behind
 * an IOMMU, or the storage of the device pool buffer.
 */
static uuid_t
__StorageId(
    _In_ const struct BcmDisplayImage* image)
{
    if (image->Backing == BcmDisplayBackingScattered) {
        return image->ShmHandle.ID;
    }
    return DMABufferStorageId(image->Buffer);
}

oserr_t
BcmDisplayStorageShare(
    _In_  struct BcmDisplayImage* image,
    _Out_ GrantToken_t*           tokenOut)
{
    GrantTokenOptions_t options;
    GrantToken_t        token;
    oserr_t             status;

    if (image == NULL || tokenOut == NULL || image->ReleaseStep != BcmDisplayImageLive) {
        return OS_EINVALPARAMS;
    }

    // Receiver Any during bring-up (Q14 of docs/display-driver-design.md):
    // the module cannot learn the security group of the graphics service
    // yet. Read and write, because the GPU renders into the image.
    options = (GrantTokenOptions_t) {
        .ResourceType = GrantTokenResourceTypeSHM,
        .TargetType = GrantTokenTargetTypeAny,
        .TargetGlobalHandleID = UUID_INVALID,
        .Scope = GrantTokenScopeRead | GrantTokenScopeWrite,
        .Data.SHM.Offset = 0U,
        .Data.SHM.Length = (uint32_t)image->Size,
        .Flags = 0U
    };

    // OSGrantTokenCreate may write partial bytes before failing. Copy out
    // only after it succeeds.
    status = OSGrantTokenCreate(__StorageId(image), &options, &token);
    if (status != OS_EOK) {
        ERROR("bcm-display: OSGrantTokenCreate for the shared token of storage %u (%llu bytes) failed: %u",
              __StorageId(image), (unsigned long long)image->Size, status);
        return status;
    }
    *tokenOut = token;
    return OS_EOK;
}

oserr_t
BcmDisplayStorageUnshare(
    _In_ const GrantToken_t* token)
{
    oserr_t status;

    if (token == NULL) {
        return OS_EINVALPARAMS;
    }
    status = OSGrantTokenRevoke(token->ControlHandleID);
    if (status != OS_EOK) {
        ERROR("bcm-display: OSGrantTokenRevoke of the shared token of export %u failed: %u",
              token->ExportGlobalHandleID, status);
        return status;
    }
    return OS_EOK;
}

oserr_t
BcmDisplayStorageBeginUse(
    _In_    struct BcmDisplayImage* image,
    _InOut_ struct DMAUse*          use)
{
    if (image == NULL || use == NULL) {
        return OS_EINVALPARAMS;
    }
    if (image->Backing != BcmDisplayBackingScattered) {
        return OS_EOK;
    }
    return DMABeginUse(image->Mapping, use, SHMWaitNonBlocking, NULL);
}

oserr_t
BcmDisplayStorageEndUse(
    _InOut_ struct DMAUse* use)
{
    if (use == NULL) {
        return OS_EINVALPARAMS;
    }
    if (use->Mapping == NULL) {
        return OS_EOK;
    }
    return DMAEndUse(use);
}
