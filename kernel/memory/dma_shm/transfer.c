/**
 * Copyright, Philip Meulengracht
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
 * Streaming and persistent DMA transfer calls over mapped SHM buffers. Copies
 * bounce payloads, acquires range access, and triggers cache maintenance
 * before and after device transfers.
 */

//#define __TRACE

#include <debug.h>
#include <limits.h>
#include <string.h>

#include "private.h"

/**
 * @brief Check that a mapping can be used by the device right now.
 *
 * @return OS_EOK for a Ready mapping, OS_ECANCELLED if it was stopped, or
 *         OS_EBUSY if it is still being prepared or is being released.
 */
static oserr_t
__CheckMappingReady(
    _In_ const struct SHMDeviceMapping* mapping)
{
    if (mapping->State == SHMDeviceMappingReady) {
        return OS_EOK;
    }
    return mapping->State == SHMDeviceMappingStopped ? OS_ECANCELLED : OS_EBUSY;
}

// Copy the CPU's data into the bounce pages, so the device can read it. The
// offset counts from the first requested byte, in the source and in the
// payload inside the bounce storage.
static void
__CopyToBounce(
    _In_ const struct SHMDeviceMapping* mapping,
    _In_ size_t                         offset,
    _In_ size_t                         length)
{
    const SHMDeviceBounce_t* bounce = &mapping->Stream.Bounce;

    memcpy(
        (void*)(bounce->BounceMapping + __SHMDeviceBouncePayloadOffset(bounce) + offset),
        (const void*)(bounce->SourceMapping + bounce->SourceOffset + offset),
        length
    );
}

// Copy the data the device wrote from the bounce pages back to the buffer.
static void
__CopyFromBounce(
    _In_ const struct SHMDeviceMapping* mapping,
    _In_ size_t                         offset,
    _In_ size_t                         length)
{
    const SHMDeviceBounce_t* bounce = &mapping->Stream.Bounce;

    memcpy(
        (void*)(bounce->SourceMapping + bounce->SourceOffset + offset),
        (const void*)(bounce->BounceMapping + __SHMDeviceBouncePayloadOffset(bounce) + offset),
        length
    );
}

oserr_t
SHMDeviceSyncForDevice(
    _In_     SHMDeviceOperation_t*       operation,
    _In_     struct SHMDeviceMapping*    mapping,
    _In_     size_t                      offset,
    _In_     size_t                      length,
    _In_Opt_ const struct SHMAccessWait* wait)
{
    oserr_t status;

    // A transfer must cover at least one byte.
    if (mapping == NULL || !__SHMDeviceMappingIsStreaming(mapping) || length == 0) {
        return OS_EINVALPARAMS;
    }

    status = __CheckMappingReady(mapping);
    if (status != OS_EOK) {
        return status;
    }

    if (!RangeContains(0, mapping->Length, offset, length)) {
        return OS_EINVALPARAMS;
    }

    if (!SHMDeviceOperationIsValid(operation, mapping->Context, mapping, SHMDeviceOperationSubmit)) {
        return OS_EINVALPARAMS;
    }

    status = SHMDeviceOperationBeginAccess(
        operation,
        &mapping->Access,
        offset,
        length,
        __SHMDeviceMappingWrites(mapping) ? SHMAccessModeWrite : SHMAccessModeRead,
        wait
    );
    if (status != OS_EOK) {
        return status;
    }

    // If bounce pages are in use, copy the CPU's data into them before the
    // device reads it. A device that only writes does not need the old
    // contents, so skip the copy.
    if (mapping->Stream.Bounce.Mode != SHMDeviceBounceNone && mapping->Direction != DMAFromDevice) {
        __CopyToBounce(mapping, offset, length);
    }

    SHMDeviceCachePrepareForDevice(mapping, offset, length);
    mapping->Stream.Offset = offset;
    mapping->Stream.Length = length;
    return SHMDeviceOperationCheck(operation);
}

oserr_t
SHMDeviceSyncForCpu(
    _In_ SHMDeviceOperation_t*    operation,
    _In_ struct SHMDeviceMapping* mapping,
    _In_ size_t                   length)
{
    size_t  offset;
    oserr_t status;

    // A transfer can stop before the device wrote any bytes, so a length of
    // zero is allowed. The CPU can then use the buffer again.
    if (mapping == NULL || !__SHMDeviceMappingIsStreaming(mapping)) {
        return OS_EINVALPARAMS;
    }

    status = __CheckMappingReady(mapping);
    if (status != OS_EOK) {
        return status;
    }

    if (!SHMDeviceOperationIsValid(operation, mapping->Context, mapping, SHMDeviceOperationComplete)) {
        return OS_EINVALPARAMS;
    }

    // The mapping must have an active device transfer.
    if (SHMAccessGetPhase(&mapping->Access) != SHMAccessActive) {
        return OS_EINVALPARAMS;
    }

    if (length > mapping->Stream.Length) {
        return OS_EINVALPARAMS;
    }

    offset = mapping->Stream.Offset;
    SHMDeviceCompleteForCpu(mapping, offset, length);

    // If bounce pages are in use, copy only the bytes the device completed
    // back to the buffer. Data outside that range stays as the CPU left it.
    if (mapping->Stream.Bounce.Mode != SHMDeviceBounceNone && __SHMDeviceMappingWrites(mapping)) {
        __CopyFromBounce(mapping, offset, length);
    }

    SHMAccessEnd(&mapping->Access);
    return OS_EOK;
}

oserr_t
SHMDeviceBeginUse(
    _In_     SHMDeviceOperation_t*       operation,
    _In_     struct SHMDeviceMapping*    mapping,
    _In_Opt_ const struct SHMAccessWait* wait)
{
    oserr_t status;

    if (mapping == NULL || mapping->Kind != SHMDeviceMappingPersistent) {
        return OS_EINVALPARAMS;
    }

    status = __CheckMappingReady(mapping);
    if (status != OS_EOK) {
        return status;
    }
    if (mapping->Persistent.Uses == UINT_MAX) {
        WARNING("SHMDeviceBeginUse: mapping %p use count is at its maximum", mapping);
        return OS_EOVERFLOW;
    }

    if (!SHMDeviceOperationIsValid(operation, mapping->Context, mapping, SHMDeviceOperationSubmit)) {
        return OS_EINVALPARAMS;
    }

    // The first use reserves the whole range, which keeps the CPU away until
    // every use has completed. Later uses only extend that reservation and skip
    // the cache work. Repeating it could write old cached CPU data over bytes
    // that a running device is writing.
    if (mapping->Persistent.Uses == 0) {
        status = SHMDeviceOperationBeginAccess(
            operation,
            &mapping->Access,
            0,
            mapping->Length,
            __SHMDeviceMappingWrites(mapping) ? SHMAccessModeWrite : SHMAccessModeRead,
            wait
        );
        if (status != OS_EOK) {
            return status;
        }
        SHMDeviceCachePrepareForDevice(mapping, 0, mapping->Length);
    } else {
        status = SHMAccessExtend(&mapping->Access);
        if (status != OS_EOK) {
            return status;
        }
    }
    mapping->Persistent.Uses++;
    return SHMDeviceOperationCheck(operation);
}

oserr_t
SHMDeviceEndUse(
    _In_ SHMDeviceOperation_t*    operation,
    _In_ struct SHMDeviceMapping* mapping)
{
    oserr_t status;

    if (mapping == NULL || mapping->Kind != SHMDeviceMappingPersistent) {
        return OS_EINVALPARAMS;
    }

    status = __CheckMappingReady(mapping);
    if (status != OS_EOK) {
        return status;
    }

    if (mapping->Persistent.Uses == 0) {
        return OS_EINVALPARAMS;
    }

    if (!SHMDeviceOperationIsValid(operation, mapping->Context, mapping, SHMDeviceOperationComplete)) {
        return OS_EINVALPARAMS;
    }

    // The driver must have confirmed that this use finished or was stopped.
    // The CPU may touch the mapping again only after the last use ends, so the
    // cache sync and the release of the range reservation happen only then.
    if (mapping->Persistent.Uses == 1) {
        SHMDeviceCompleteForCpu(mapping, 0, mapping->Length);
        SHMAccessEnd(&mapping->Access);
    }
    mapping->Persistent.Uses--;
    return OS_EOK;
}
