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
 * Translated address spaces. The device does not use physical addresses here.
 * It uses IOVAs (I/O virtual addresses), which the IOMMU translates to the
 * physical address of the buffer. This file creates and destroys such spaces
 * and prepares, installs and removes the mappings inside them. The IOMMU
 * hardware itself is driven through the locked unit dispatch helpers.
 */

#include <debug.h>
#include <heap.h>
#include <limits.h>
#include <string.h>
#include <utils/align.h>

#include "private.h"

/**
 * @brief Software record of one mapping in a translated address space.
 *
 * It ties together the IOVA range the device uses, the backend's own record
 * of the mapping, and a private copy of the physical extents behind it.
 *
 * Config points into the Extents copy at the end of this allocation. The
 * backend may keep those pointers, even after a call that timed out, so this
 * allocation is freed last. The IOVA range stays reserved until the backend
 * reports that the removal has finished, because the device can reach the
 * memory until then. Shared table pages belong to the backend space and are
 * freed only when that space is destroyed.
 *
 * Allocation is NULL for a fixed mapping. Its device address equals its physical
 * address and lies where the allocator never hands anything out, so it has no
 * IOVA range to give back.
 */
struct DMATranslatedMapping {
    DMAIOVAAllocation_t*    Allocation;
    void*                   BackendMapping;
    DMAIOMMUMappingConfig_t Config;
    SHMSG_t                 Extents[];
};

oserr_t
DMATranslatedSpaceDestroy(
    _In_ DMAAddressSpace_t* space)
{
    DMAIOMMUUnit_t* unit = space->Translated.Unit;
    oserr_t         status;

    // Every mapping is gone at this point. If the allocator says some IOVA
    // ranges are still in use, leave the backend root and the unit's space
    // count alone. Freeing memory that something may still use is worse.
    status = DMAIOVAAllocatorDestroy(&space->Translated.Allocator);
    if (status != OS_EOK) {
        ERROR("DMATranslatedSpaceDestroy: translated space %p kept, IOVA allocator destroy failed: %u",
              (void*)space, status);
        return status;
    }

    DMAIOMMUUnitDestroySpace(unit, &space->Translated.BackendSpace);

    TRACE("DMATranslatedSpaceDestroy: translated space %p destroyed on unit %p", (void*)space, (void*)unit);
    return OS_EOK;
}

oserr_t
DMATranslatedSpacePrepareHardwareIDs(
    _In_    DMAAddressSpace_t* space,
    _In_    const uint32_t*    hardwareIDs,
    _In_    uint32_t           hardwareIDCount,
    _InOut_ void**             connectionOut)
{
    if (space == NULL || space->Mode != DMAAddressSpaceTranslated) {
        ERROR("DMATranslatedSpacePrepareHardwareIDs: space %p is not translated", (void*)space);
        return OS_EINVALPARAMS;
    }

    return DMAIOMMUUnitPrepareHardwareIDs(
        space->Translated.Unit,
        space->Translated.BackendSpace,
        hardwareIDs,
        hardwareIDCount,
        connectionOut
    );
}

oserr_t
DMATranslatedSpaceConnectHardwareIDs(
    _In_ DMAAddressSpace_t* space,
    _In_ void*              connection)
{
    if (space == NULL || space->Mode != DMAAddressSpaceTranslated) {
        ERROR("DMATranslatedSpaceConnectHardwareIDs: space %p is not translated", (void*)space);
        return OS_EINVALPARAMS;
    }

    return DMAIOMMUUnitConnectHardwareIDs(
        space->Translated.Unit,
        space->Translated.BackendSpace,
        connection
    );
}

oserr_t
DMATranslatedSpaceDestroyHardwareIDs(
    _In_      DMAAddressSpace_t*             space,
    _InOut_   void**                         connection,
    _In_      enum DMAIOMMUDisconnectMode    mode,
    _Out_Opt_ enum DMAIOMMUOperationOutcome* outcomeOut)
{
    if (space == NULL || space->Mode != DMAAddressSpaceTranslated) {
        ERROR("DMATranslatedSpaceDestroyHardwareIDs: space %p is not translated", (void*)space);
        return OS_EINVALPARAMS;
    }

    return DMAIOMMUUnitDestroyHardwareIDs(
        space->Translated.Unit,
        space->Translated.BackendSpace,
        connection,
        mode,
        outcomeOut
    );
}

oserr_t
DMAAddressSpaceCreateTranslated(
    _In_    DMAIOMMUUnit_t*        unit,
    _In_    const DMAIOVAConfig_t* config,
    _InOut_ DMAAddressSpace_t**    spaceOut)
{
    DMAAddressSpace_t* space;
    uint64_t           granularity;
    uint64_t           addressLimit;
    uint64_t           physicalLimit;
    oserr_t            status;
    oserr_t            cleanupStatus;

    if (spaceOut == NULL) {
        ERROR("DMAAddressSpaceCreateTranslated: translated space create called without an output pointer");
        return OS_EINVALPARAMS;
    }

    if (*spaceOut != NULL) {
        ERROR("DMAAddressSpaceCreateTranslated: translated space create called with an existing space %p",
              (void*)*spaceOut);
        return OS_EBUSY;
    }

    if (unit == NULL || config == NULL) {
        ERROR("DMAAddressSpaceCreateTranslated: translated space create called with unit %p and config %p",
              (void*)unit, (const void*)config);
        return OS_EINVALPARAMS;
    }

    status = DMAIOMMUUnitGetGranularity(unit, &granularity);
    if (status != OS_EOK) {
        ERROR("DMAAddressSpaceCreateTranslated: failed to query granularity for unit %p: %u", (void*)unit, status);
        return status;
    }

    status = DMAIOMMUUnitGetAddressLimit(unit, &addressLimit);
    if (status != OS_EOK) {
        ERROR("DMAAddressSpaceCreateTranslated: failed to query address limit for unit %p: %u", (void*)unit, status);
        return status;
    }

    status = DMAIOMMUUnitGetPhysicalLimit(unit, &physicalLimit);
    if (status != OS_EOK) {
        ERROR("DMAAddressSpaceCreateTranslated: failed to query physical limit for unit %p: %u", (void*)unit, status);
        return status;
    }

    if (config->Granularity != granularity || config->Bounds.Last > addressLimit) {
        ERROR("DMAAddressSpaceCreateTranslated: translated space create called with unit %p and config %p that do not match",
              (void*)unit, (const void*)config);
        return OS_EINVALPARAMS;
    }

    space = kmalloc(sizeof(DMAAddressSpace_t));
    if (space == NULL) {
        ERROR("DMAAddressSpaceCreateTranslated: failed to allocate a translated space for unit %p", (void*)unit);
        return OS_EOOM;
    }

    memset(space, 0, sizeof(DMAAddressSpace_t));
    atomic_init(&space->References, 1);
    space->Mode = DMAAddressSpaceTranslated;
    space->Translated.Unit = unit;
    space->Translated.Granularity = granularity;
    space->Translated.PhysicalLimit = physicalLimit;

    // Count the space in the unit now, even though the caller cannot see it
    // yet. The allocator is built without holding Lock, and the unit must not
    // be destroyed in the meantime. If cleanup fails later, the count also
    // keeps the unit alive so the failure can be debugged.
    status = DMAIOMMUUnitReserveSpaceSlot(unit);
    if (status != OS_EOK) {
        kfree(space);
        return status;
    }

    status = DMAIOVAAllocatorCreate(config, &space->Translated.Allocator);
    if (status != OS_EOK) {
        ERROR("DMAAddressSpaceCreateTranslated: IOVA allocator create for a space on unit %p failed: %u",
              (void*)unit, status);
        goto cleanup;
    }

    status = DMAIOMMUUnitCreateSpace(unit, &space->Translated.BackendSpace);
    if (status != OS_EOK) {
        goto cleanup;
    }

    TRACE("DMAAddressSpaceCreateTranslated: translated space %p created on unit %p", (void*)space, (void*)unit);
    *spaceOut = space;
    return OS_EOK;

cleanup:
    cleanupStatus = DMATranslatedSpaceDestroy(space);
    if (cleanupStatus != OS_EOK) {
        ERROR("DMAAddressSpaceCreateTranslated: unpublished translated space %p cleanup failed: %u",
              (void*)space, cleanupStatus);
        return status;
    }
    kfree(space);
    return status;
}

/**
 * @brief Check the physical extents of a buffer and add up their lengths.
 *
 * A granule is the smallest block the IOMMU can map. Every extent must start
 * on a granule boundary, cover whole granules and stay below the physical
 * address limit of the unit.
 *
 * @param lengthOut Receives the total length of all extents in bytes.
 * @return OS_EOK, OS_EINVALPARAMS for an empty, unaligned or out of range
 *         extent, or OS_EOVERFLOW if the total does not fit in 64 bits.
 */
static oserr_t
__ValidateExtents(
    _In_  DMAIOMMUUnit_t* unit,
    _In_  const SHMSG_t*  extents,
    _In_  int             extentCount,
    _Out_ uint64_t*       lengthOut)
{
    uint64_t total = 0;
    uint64_t granularity;
    uint64_t physicalLimit;
    oserr_t  status;

    status = DMAIOMMUUnitGetGranularity(unit, &granularity);
    if (status != OS_EOK) {
        ERROR("__ValidateExtents: failed to query granularity for unit %p: %u", (void*)unit, status);
        return status;
    }

    status = DMAIOMMUUnitGetPhysicalLimit(unit, &physicalLimit);
    if (status != OS_EOK) {
        ERROR("__ValidateExtents: failed to query physical limit for unit %p: %u", (void*)unit, status);
        return status;
    }

    for (int i = 0; i < extentCount; i++) {
        uint64_t physical = extents[i].Address;
        uint64_t length = extents[i].Length;

        // Only whole granules are accepted. The IOMMU cannot map part of a
        // granule, and rounding up would expose bytes the caller never gave
        // us. Whether the device should reach these bytes is the caller's call.
        if (length == 0 || !IsAligned64(physical, granularity) ||
            !IsAligned64(length, granularity) ||
            physical > physicalLimit ||
            length - 1 > physicalLimit - physical) {
            WARNING("__ValidateExtents: extent %i at 0x%llx with length 0x%llx cannot be mapped by unit %p",
                    i, (unsigned long long)physical, (unsigned long long)length, (void*)unit);
            return OS_EINVALPARAMS;
        }

        if (length > UINT64_MAX - total) {
            WARNING("__ValidateExtents: extent %i makes the total length overflow", i);
            return OS_EOVERFLOW;
        }
        total += length;
    }

    *lengthOut = total;
    return OS_EOK;
}

// Allocate the generic mapping and the translated record behind it, and copy
// the extents. Nothing is reserved in the IOVA allocator or the backend yet.
// The mapping starts in the Prepared state with a single segment. The caller
// fills in the segment once the IOVA range is known.
static oserr_t
__CreateMappingRecord(
    _In_  DMAAddressSpace_t*    space,
    _In_  const SHMSG_t*        extents,
    _In_  int                   extentCount,
    _In_  uint64_t              length,
    _In_  enum DMADirection     direction,
    _In_  enum DMAIOMMUPageKind kind,
    _Out_ DMAAddressMapping_t** mappingOut)
{
    DMAAddressMapping_t*    mapping;
    DMATranslatedMapping_t* translated;
    size_t                  extentBytes;

    if ((size_t)extentCount > (SIZE_MAX - sizeof(*translated)) / sizeof(SHMSG_t)) {
        ERROR("__CreateMappingRecord: %i extents are too many for one mapping record", extentCount);
        return OS_EOVERFLOW;
    }

    extentBytes = (size_t)extentCount * sizeof(SHMSG_t);

    // The device sees the whole buffer as one continuous IOVA range, so the
    // mapping only needs room for a single segment.
    mapping = kmalloc(sizeof(DMAAddressMapping_t) + sizeof(struct DMASegment));
    if (mapping == NULL) {
        ERROR("__CreateMappingRecord: failed to allocate a mapping for space %p", (void*)space);
        return OS_EOOM;
    }

    translated = kmalloc(sizeof(DMATranslatedMapping_t) + extentBytes);
    if (translated == NULL) {
        ERROR("__CreateMappingRecord: failed to allocate a translated mapping of %u bytes for space %p",
              (unsigned int)(sizeof(DMATranslatedMapping_t) + extentBytes), (void*)space);
        kfree(mapping);
        return OS_EOOM;
    }

    memset(translated, 0, sizeof(DMATranslatedMapping_t));
    mapping->Space = space;
    mapping->State = DMAAddressMappingPrepared;
    mapping->Direction = direction;
    mapping->SegmentCount = 1;
    mapping->Translated = translated;
    memcpy(translated->Extents, extents, extentBytes);
    translated->Config.Length = length;
    translated->Config.Direction = direction;
    translated->Config.Kind = kind;
    translated->Config.Extents = translated->Extents;
    translated->Config.ExtentCount = extentCount;

    *mappingOut = mapping;
    return OS_EOK;
}

// Throw away a mapping that failed to prepare. Nothing was made visible to the
// device, even if the unit failed during a backend call. Cleanup follows the
// same path as a caller that drops a prepared mapping, and it needs no memory
// allocation.
static void
__DiscardPreparedMapping(
    _In_ DMAAddressMapping_t* mapping)
{
    DMATranslatedMapping_t* translated = mapping->Translated;
    oserr_t                 status;

    status = DMATranslatedMappingRelease(mapping);
    if (status != OS_EOK) {
        // Only the IOVA release can fail for a prepared mapping. The range
        // stays reserved and is lost, but the backend record was never
        // installed and can still be destroyed. Do that now, so the backend
        // holds no pointers into this memory when the caller drops its
        // reference on the space.
        ERROR("__DiscardPreparedMapping: unpublished IOVA allocation %p stranded: %u",
              (void*)translated->Allocation, status);
        DMAIOMMUUnitDestroyMapping(
            mapping->Space->Translated.Unit,
            mapping->Space->Translated.BackendSpace,
            &translated->BackendMapping
        );
        kfree(translated);
    }
    kfree(mapping);
}

// Prepare a mapping of extents that __ValidateExtents accepted, with length as
// their total. The device address is the only difference between the two kinds of
// mapping. With a request, the allocator picks the address as the request asks.
// Without one the mapping is fixed: it starts at the physical address of its
// first extent, and nothing is taken from the allocator.
static oserr_t
__PrepareMapping(
    _In_    DMAAddressSpace_t*      space,
    _In_    const SHMSG_t*          extents,
    _In_    int                     extentCount,
    _In_    uint64_t                length,
    _In_Opt_ const DMAIOVARequest_t* request,
    _In_    enum DMADirection       direction,
    _In_    enum DMAIOMMUPageKind   kind,
    _InOut_ DMAAddressMapping_t**   mappingOut)
{
    DMAAddressMapping_t*    mapping;
    DMATranslatedMapping_t* translated;
    oserr_t                 status;

    status = __CreateMappingRecord(
        space,
        extents,
        extentCount,
        length,
        direction,
        kind,
        &mapping
    );
    if (status != OS_EOK) {
        return status;
    }
    translated = mapping->Translated;

    // Set the device address before calling the backend. The backend may keep
    // pointers to the config, so it must not change from here on. The allocator
    // reserves one continuous block of IOVA space for the whole buffer.
    if (request != NULL) {
        status = DMAIOVAAllocate(
            space->Translated.Allocator,
            request,
            &translated->Allocation
        );
        if (status != OS_EOK) {
            WARNING("__PrepareMapping: no IOVA range of 0x%llx bytes for space %p: %u",
                    (unsigned long long)length, (void*)space, status);
            goto cleanup;
        }
        translated->Config.DeviceAddress = DMAIOVAAllocationRange(translated->Allocation)->First;
    } else {
        translated->Config.DeviceAddress = extents[0].Address;
    }
    mapping->Segments[0].Address = translated->Config.DeviceAddress;
    mapping->Segments[0].Length = length;

    status = DMAIOMMUUnitPrepareMapping(
        space->Translated.Unit,
        space->Translated.BackendSpace,
        &translated->Config,
        &translated->BackendMapping
    );
    if (status != OS_EOK) {
        goto cleanup;
    }

    *mappingOut = mapping;
    return OS_EOK;

cleanup:
    __DiscardPreparedMapping(mapping);
    return status;
}

oserr_t
DMATranslatedMappingPrepare(
    _In_    DMAAddressSpace_t*               space,
    _In_    const SHMSG_t*                   extents,
    _In_    int                              extentCount,
    _In_    uint64_t                         addressLimit,
    _In_    enum DMADirection                direction,
    _In_    const struct DMAMapRequirements* requirements,
    _In_    enum DMAIOMMUPageKind            kind,
    _InOut_ DMAAddressMapping_t**            mappingOut)
{
    DMAIOVARequest_t request = { 0 };
    oserr_t          status;

    status = DMAAddressSpaceCheck(space);
    if (status != OS_EOK) {
        WARNING("DMATranslatedMappingPrepare: space %p cannot prepare a mapping, its unit has failed: %u",
                (void*)space, status);
        return status;
    }

    status = __ValidateExtents(
        space->Translated.Unit,
        extents,
        extentCount,
        &request.Length
    );
    if (status != OS_EOK) {
        return status;
    }

    if (requirements != NULL) {
        request.Alignment = requirements->AddressAlignment;
        if (requirements->LengthAlignment != 0 &&
            !IsAligned64(request.Length, requirements->LengthAlignment)) {
            // An alignment refusal describes the pages, so it is traced.
            // DMAAddressMappingPrepare leaves logging it to its caller.
            TRACE("DMATranslatedMappingPrepare: mapping length 0x%llx does not meet length alignment 0x%llx",
                  (unsigned long long)request.Length,
                  (unsigned long long)requirements->LengthAlignment);
            return OS_ENOTSUPPORTED;
        }
    }
    request.Limit = addressLimit;

    return __PrepareMapping(
        space,
        extents,
        extentCount,
        request.Length,
        &request,
        direction,
        kind,
        mappingOut
    );
}

oserr_t
DMATranslatedMappingPrepareFixed(
    _In_    DMAAddressSpace_t*    space,
    _In_    const SHMSG_t*        extent,
    _In_    enum DMAIOMMUPageKind kind,
    _InOut_ DMAAddressMapping_t** mappingOut)
{
    DMAIOVARange_t range;
    uint64_t       addressLimit;
    uint64_t       length;
    oserr_t        status;

    status = DMAAddressSpaceCheck(space);
    if (status != OS_EOK) {
        WARNING("DMATranslatedMappingPrepareFixed: space %p cannot prepare a mapping, its unit has failed: %u",
                (void*)space, status);
        return status;
    }

    status = __ValidateExtents(
        space->Translated.Unit,
        extent,
        1,
        &length
    );
    if (status != OS_EOK) {
        return status;
    }

    status = DMAIOMMUUnitGetAddressLimit(space->Translated.Unit, &addressLimit);
    if (status != OS_EOK) {
        ERROR("DMATranslatedMappingPrepareFixed: failed to query address limit for unit %p: %u",
              (void*)space->Translated.Unit, status);
        return status;
    }

    // The checks above keep the range below the physical limit, so its last
    // address does not wrap. The allocator keeps its own addresses below the
    // address limit of the unit, but this range does not come from it.
    range.First = extent->Address;
    range.Last = range.First + (length - 1);
    if (range.Last > addressLimit) {
        WARNING("DMATranslatedMappingPrepareFixed: range 0x%llx-0x%llx is above the address limit 0x%llx of unit %p",
                (unsigned long long)range.First, (unsigned long long)range.Last,
                (unsigned long long)addressLimit, (void*)space->Translated.Unit);
        return OS_EINVALPARAMS;
    }

    // A later buffer must never get a device address inside this range, and no
    // allocation records the range.
    if (!DMAIOVARangeIsKeptOut(space->Translated.Allocator, &range)) {
        WARNING("DMATranslatedMappingPrepareFixed: the allocator of space %p can hand out addresses of 0x%llx-0x%llx",
                (void*)space, (unsigned long long)range.First, (unsigned long long)range.Last);
        return OS_EINVALPARAMS;
    }

    return __PrepareMapping(
        space,
        extent,
        1,
        length,
        NULL,
        DMABidirectional,
        kind,
        mappingOut
    );
}

oserr_t
DMATranslatedMappingInstall(
    _In_ DMAAddressMapping_t* mapping)
{
    DMAAddressSpace_t*            space = mapping->Space;
    enum DMAIOMMUOperationOutcome outcome;
    oserr_t                       status;

    status = DMAIOMMUUnitInstallMapping(
        space->Translated.Unit,
        space->Translated.BackendSpace,
        mapping->Translated->BackendMapping,
        &outcome
    );
    if (outcome == DMAIOMMUOperationCompleted) {
        mapping->State = DMAAddressMappingInstalled;
    } else if (outcome == DMAIOMMUOperationAttempted) {
        // The backend ran and failed or the unit failed before completion.
        // Record InstallStarted so a later release removes any partial entry.
        mapping->State = DMAAddressMappingInstallStarted;
    }
    return status;
}

// Ask the backend to remove an installed mapping, and wait until the IOMMU no
// longer uses the old translation. Called with no lock held. The state tells a
// later retry how far the removal got.
static oserr_t
__RemoveFromIOMMU(
    _InOut_ DMAAddressMapping_t* mapping)
{
    DMAAddressSpace_t*            space = mapping->Space;
    enum DMAIOMMUOperationOutcome outcome;
    oserr_t                       status;

    status = DMAIOMMUUnitRemoveMapping(
        space->Translated.Unit,
        space->Translated.BackendSpace,
        mapping->Translated->BackendMapping,
        &outcome
    );
    if (outcome == DMAIOMMUOperationCompleted) {
        // Record that the removal is done before the caller releases the IOVA
        // range. If the release fails and the caller retries, the backend removal
        // is not run a second time.
        mapping->State = DMAAddressMappingRemoved;
    } else if (outcome == DMAIOMMUOperationAttempted) {
        mapping->State = DMAAddressMappingRemoving;
    }
    return status;
}

oserr_t
DMATranslatedMappingRelease(
    _In_ DMAAddressMapping_t* mapping)
{
    DMAAddressSpace_t*      space = mapping->Space;
    DMATranslatedMapping_t* translated = mapping->Translated;
    oserr_t                 status;

    // A mapping that was only prepared, or is already removed, has nothing
    // in the IOMMU to undo. Otherwise remove it from the IOMMU first. The
    // device must have stopped using the IOVA range before this is called.
    if (mapping->State != DMAAddressMappingPrepared && mapping->State != DMAAddressMappingRemoved) {
        status = __RemoveFromIOMMU(mapping);
        if (status != OS_EOK) {
            return status;
        }
    }

    // A fixed mapping, or one whose allocation failed, has no allocation. The
    // call then does nothing and succeeds.
    status = DMAIOVAAllocationRelease(&translated->Allocation);
    if (status != OS_EOK) {
        const DMAIOVARange_t* range = DMAIOVAAllocationRange(translated->Allocation);

        ERROR("DMATranslatedMappingRelease: IOVA release 0x%llx-0x%llx failed: %u",
              (unsigned long long)range->First, (unsigned long long)range->Last, status);
        return status;
    }

    DMAIOMMUUnitDestroyMapping(
        space->Translated.Unit,
        space->Translated.BackendSpace,
        &translated->BackendMapping
    );
    kfree(translated);
    mapping->Translated = NULL;
    return OS_EOK;
}
