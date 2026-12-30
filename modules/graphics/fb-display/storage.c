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
 * Image storage
 * - Every image is ordinary SHM memory. The module and the client map the same cached
 *   pages, and only CPUs touch them, so no cache work is needed.
 * - An image has the token of the client that made it, and can get a second one
 *   (share_image). display-common keeps the second one and revokes it before it asks
 *   for the image to be freed.
 */

#include <os/syslog.h>
#include <os/grants.h>
#include <os/memory.h>
#include <os/shm.h>
#include <stdlib.h>

#include "device.h"

// Makes a token for the whole memory of an image, for reading and writing. The output is
// unchanged on failure, as OSGrantTokenCreate can write a part of a token before it
// fails.
static oserr_t
__CreateToken(
    _In_  const struct FbDisplayImage* image,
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

    status = OSGrantTokenCreate(image->Memory.ID, &options, &token);
    if (status != OS_EOK) {
        ERROR("fb-display: making a token for %llu bytes of image memory %u failed: %u",
              (unsigned long long)image->Size, image->Memory.ID, status);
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
        ERROR("fb-display: revoking image token %u failed: %u", token->ControlHandleID, status);
    }
    return status;
}

oserr_t
FbDisplayStorageCreate(
    _In_  uint64_t                    size,
    _In_  uint64_t                    receiver,
    _Out_ struct DisplayImageStorage* storageOut)
{
    struct FbDisplayImage* image;
    size_t                 pageSize = MemoryPageSize();
    SHM_t                  memory = {
        // No key, as a key would be a name for the memory that every process can use.
        .Key = NULL,
        .Flags = SHM_COMMIT | SHM_CLEAN,
        .Access = SHM_ACCESS_READ | SHM_ACCESS_WRITE
    };
    oserr_t                status;
    oserr_t                undoStatus;

    // A token names a security group with 32 bits. A wider number would name another
    // group.
    if (receiver == UUID_INVALID || receiver > UINT32_MAX) {
        ERROR("fb-display: receiver %llu of an image is no security group", (unsigned long long)receiver);
        return OS_EPERMISSIONS;
    }

    image = calloc(1, sizeof(*image));
    if (image == NULL) {
        ERROR("fb-display: no memory for the record of an image");
        return OS_EOOM;
    }

    // display-common has checked the size against FB_DISPLAY_MAX_IMAGE_BYTES, so the sum
    // cannot overflow.
    image->State = FbDisplayImageLive;
    image->Size = ((size + pageSize - 1U) / pageSize) * pageSize;
    memory.Size = (size_t)image->Size;
    status = SHMCreate(&memory, &image->Memory);
    if (status != OS_EOK) {
        ERROR("fb-display: making an image of %llu bytes failed: %u", (unsigned long long)image->Size, status);
        free(image);
        return status;
    }

    status = __CreateToken(image, GrantTokenTargetTypeSpecific, (uuid_t)receiver, &image->Token);
    if (status != OS_EOK) {
        undoStatus = SHMRelease(&image->Memory);
        if (undoStatus != OS_EOK) {
            // The memory stays until the module ends. Nothing refers to it any more.
            ERROR("fb-display: freeing the image without a token failed: %u", undoStatus);
        }
        free(image);
        return status;
    }

    storageOut->Storage = image;
    storageOut->Token = image->Token;
    storageOut->Size = image->Size;
    return OS_EOK;
}

oserr_t
FbDisplayStorageDestroy(
    _In_ struct FbDisplayImage* image)
{
    oserr_t status;

    if (image->State == FbDisplayImageLive) {
        status = __RevokeToken(&image->Token);
        if (status != OS_EOK) {
            return status;
        }
        image->State = FbDisplayImageTokenRevoked;
    }

    status = SHMRelease(&image->Memory);
    if (status != OS_EOK) {
        ERROR("fb-display: freeing an image of %llu bytes failed: %u", (unsigned long long)image->Size, status);
        return status;
    }
    free(image);
    return OS_EOK;
}

oserr_t
FbDisplayStorageShare(
    _In_  const struct FbDisplayImage* image,
    _Out_ GrantToken_t*                tokenOut)
{
    // Any process can attach the token, as for the images of bcm-display (Q14 of
    // docs/display-driver-design.md).
    return __CreateToken(image, GrantTokenTargetTypeAny, UUID_INVALID, tokenOut);
}

oserr_t
FbDisplayStorageUnshare(
    _In_ const GrantToken_t* token)
{
    return __RevokeToken(token);
}
