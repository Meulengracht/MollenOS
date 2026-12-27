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
 * Common DMA address-space and mapping dispatcher. Handles reference counting,
 * argument checks, prepare/install/release sequencing, and cached limit queries.
 */

#include <debug.h>
#include <heap.h>
#include <limits.h>
#include <utils/align.h>

#include "private.h"

oserr_t
DMAAddressSpaceAcquire(
    _In_ DMAAddressSpace_t* space)
{
    unsigned int references;

    // The space must stay allocated during this call, which needs an existing
    // reference or a locked Ready domain. A count of zero means the creator is
    // destroying the space, so no new reference may be added.
    if (space == NULL) {
        ERROR("DMAAddressSpaceAcquire: address space acquire called without a space");
        return OS_EINVALPARAMS;
    }

    references = atomic_load(&space->References);
    do {
        if (references == 0) {
            WARNING("DMAAddressSpaceAcquire: address space %p is being destroyed, cannot acquire", (void*)space);
            return OS_ECANCELLED;
        }

        if (references == UINT_MAX) {
            ERROR("DMAAddressSpaceAcquire: address space %p reference count overflow", (void*)space);
            return OS_EOVERFLOW;
        }
    } while (!atomic_compare_exchange_weak(&space->References, &references, references + 1));
    return OS_EOK;
}

static bool
__RequirementsValid(
    _In_Opt_ const struct DMAMapRequirements* requirements)
{
    if (requirements == NULL) {
        return true;
    }

    // Alignment checks use bit masks, which require powers of two.
    // Zero disables the requirement.
    return IsZeroOrPowerOfTwo64(requirements->AddressAlignment) &&
           IsZeroOrPowerOfTwo64(requirements->LengthAlignment);
}

void
DMAAddressSpaceRelease(
    _InOut_ DMAAddressSpace_t** space)
{
    DMAAddressSpace_t* released;
    oserr_t            status;

    if (space == NULL || *space == NULL) {
        return;
    }

    // Clear the caller's pointer so repeated cleanup cannot decrement the
    // count again. Other references keep the address ranges available.
    released = *space;
    *space = NULL;

    if (atomic_fetch_sub(&released->References, 1) == 1) {
        if (released->Mode == DMAAddressSpaceTranslated) {
            status = DMATranslatedSpaceDestroy(released);
            if (status != OS_EOK) {
                // This function returns nothing, so the error can only be
                // logged. Leave the space and its unit allocated, because
                // something may still point to them.
                ERROR("DMAAddressSpaceRelease: final address-space cleanup %p failed: %u", (void*)released, status);
                return;
            }
        }
        kfree(released);
    }
}

oserr_t
DMAAddressSpaceDestroy(
    _InOut_ DMAAddressSpace_t** space)
{
    DMAAddressSpace_t* released;
    unsigned int       expected = 1;
    oserr_t            status;

    if (space == NULL || *space == NULL) {
        return OS_EOK;
    }

    // Keep a local copy of the pointer. The caller's pointer is only cleared
    // once destruction has succeeded, so a failed call can be retried.
    released = *space;

    // Change the count from 1 to 0. This only works when the creator's
    // reference is the last one, and a count of zero stops
    // DMAAddressSpaceAcquire from adding new references. The creator must
    // already prevent other threads from finding this space.
    if (!atomic_compare_exchange_strong(&released->References, &expected, 0)) {
        WARNING("DMAAddressSpaceDestroy: address space %p still has %u references", (void*)released, expected);
        return OS_EBUSY;
    }

    if (released->Mode == DMAAddressSpaceTranslated) {
        status = DMATranslatedSpaceDestroy(released);
        if (status != OS_EOK) {
            ERROR("DMAAddressSpaceDestroy: address space %p cleanup failed: %u", (void*)released, status);
            atomic_store(&released->References, 1);
            return status;
        }
    }

    kfree(released);
    *space = NULL;
    return OS_EOK;
}

uint64_t
DMAAddressSpaceGetGranularity(
    _In_ const DMAAddressSpace_t* space)
{
    if (space->Mode != DMAAddressSpaceTranslated) {
        return 0;
    }
    return space->Translated.Granularity;
}

uint64_t
DMAAddressSpaceGetPhysicalLimit(
    _In_ const DMAAddressSpace_t* space)
{
    if (space->Mode != DMAAddressSpaceTranslated) {
        return UINT64_MAX;
    }
    return space->Translated.PhysicalLimit;
}

oserr_t
DMAAddressSpaceCheck(
    _In_ const DMAAddressSpace_t* space)
{
    oserr_t status;

    if (space == NULL) {
        ERROR("DMAAddressSpaceCheck: address space check called without a space");
        return OS_EINVALPARAMS;
    }

    // The unit failure was logged once when it was reported. Many DMA paths,
    // the failure pass of every event read among them, check the space again
    // and again afterwards, so this is only traced. Callers that refuse work
    // because of it log their own context.
    if (space->Mode == DMAAddressSpaceTranslated) {
        status = DMAIOMMUUnitCheck(space->Translated.Unit);
        if (status != OS_EOK) {
            TRACE("DMAAddressSpaceCheck: address space %p belongs to a failed IOMMU unit", (const void*)space);
            return status;
        }
    }
    return OS_EOK;
}

oserr_t
DMAAddressSpaceCheckDirectExtents(
    _In_     const DMAAddressSpace_t*         space,
    _In_     const SHMSG_t*                   extents,
    _In_     int                              extentCount,
    _In_     uint64_t                         addressLimit,
    _In_Opt_ const struct DMAMapRequirements* requirements)
{
    uint32_t segmentCount = 0;

    if (space == NULL || extents == NULL || extentCount <= 0) {
        ERROR("DMAAddressSpaceCheckDirectExtents: invalid space %p, extents %p, count %i",
              (const void*)space, (const void*)extents, extentCount);
        return OS_EINVALPARAMS;
    }

    if (!__RequirementsValid(requirements)) {
        ERROR("DMAAddressSpaceCheckDirectExtents: alignment requirements are not powers of two");
        return OS_EINVALPARAMS;
    }

    return DMADirectWalkSegments(
        space,
        addressLimit,
        extents,
        extentCount,
        requirements,
        NULL,
        &segmentCount
    );
}

oserr_t
DMAAddressMappingPrepare(
    _In_    DMAAddressSpace_t*               space,
    _In_    const SHMSG_t*                   extents,
    _In_    int                              extentCount,
    _In_    uint64_t                         addressLimit,
    _In_    enum DMADirection                direction,
    _In_    const struct DMAMapRequirements* requirements,
    _InOut_ DMAAddressMapping_t**            mappingOut)
{
    DMAAddressMapping_t* mapping = NULL;
    oserr_t              status;

    if (mappingOut == NULL) {
        ERROR("DMAAddressMappingPrepare: mapping prepare called without an output pointer");
        return OS_EINVALPARAMS;
    }

    if (*mappingOut != NULL) {
        ERROR("DMAAddressMappingPrepare: mapping prepare called with an existing mapping %p", (void*)*mappingOut);
        return OS_EBUSY;
    }

    if (space == NULL || extents == NULL || extentCount <= 0) {
        ERROR("DMAAddressMappingPrepare: invalid mapping prepare space %p, extents %p, count %i",
              (void*)space, (const void*)extents, extentCount);
        return OS_EINVALPARAMS;
    }

    if (direction != DMAToDevice && direction != DMAFromDevice && direction != DMABidirectional) {
        ERROR("DMAAddressMappingPrepare: invalid mapping direction %i", (int)direction);
        return OS_EINVALPARAMS;
    }

    if (!__RequirementsValid(requirements)) {
        ERROR("DMAAddressMappingPrepare: mapping alignment requirements are not powers of two");
        return OS_EINVALPARAMS;
    }

    // The mapping gets its own space reference before the helper runs. If the
    // helper fails, only that new reference is dropped and the caller's
    // reference stays as it was.
    status = DMAAddressSpaceAcquire(space);
    if (status != OS_EOK) {
        ERROR("DMAAddressMappingPrepare: failed to reference address space %p: %u", (void*)space, status);
        return status;
    }

    if (space->Mode == DMAAddressSpaceDirect) {
        status = DMADirectMappingPrepare(
            space,
            extents,
            extentCount,
            addressLimit,
            direction,
            requirements,
            &mapping
        );
    } else {
        status = DMATranslatedMappingPrepare(
            space,
            extents,
            extentCount,
            addressLimit,
            direction,
            requirements,
            DMAIOMMUPageRam,
            &mapping
        );
    }
    if (status != OS_EOK) {
        // OS_ENOENT (the device cannot reach a page) and OS_ENOTSUPPORTED (the
        // pages break an alignment rule) describe the pages. A mapping that
        // may bounce falls back on them, so they are only traced here. The
        // caller logs them when the request cannot continue.
        if (status == OS_ENOENT || status == OS_ENOTSUPPORTED) {
            TRACE("DMAAddressMappingPrepare: space %p cannot use the pages as they are: %u", (void*)space, status);
        } else {
            ERROR("DMAAddressMappingPrepare: mapping prepare on space %p failed: %u", (void*)space, status);
        }
        DMAAddressSpaceRelease(&space);
        return status;
    }

    *mappingOut = mapping;
    return OS_EOK;
}

oserr_t
DMAAddressMappingPrepareRegisterPage(
    _In_    DMAAddressSpace_t*    space,
    _In_    uint64_t              physicalPage,
    _In_    uint64_t              addressLimit,
    _In_    enum DMADirection     direction,
    _InOut_ DMAAddressMapping_t** mappingOut)
{
    DMAAddressMapping_t* mapping = NULL;
    SHMSG_t              extent = { .Address = (uintptr_t)physicalPage, .Length = DMA_REGISTER_PAGE_SIZE };
    oserr_t              status;

    if (space == NULL || mappingOut == NULL || space->Mode != DMAAddressSpaceTranslated ||
        (direction != DMAFromDevice && direction != DMAToDevice && direction != DMABidirectional)) {
        ERROR("DMAAddressMappingPrepareRegisterPage: space %p does not translate, output %p is missing "
              "or direction %i is invalid",
              (void*)space, (void*)mappingOut, (int)direction);
        return OS_EINVALPARAMS;
    }

    if (*mappingOut != NULL) {
        ERROR("DMAAddressMappingPrepareRegisterPage: called with an existing mapping %p", (void*)*mappingOut);
        return OS_EBUSY;
    }

    // An extent holds a pointer-sized address, which cuts addresses above
    // 4 GiB short on i386.
    if (extent.Address != physicalPage) {
        ERROR("DMAAddressMappingPrepareRegisterPage: physical page 0x%llx does not fit in an extent",
              (unsigned long long)physicalPage);
        return OS_EINVALPARAMS;
    }

    // As for a buffer, the mapping holds its own space reference, and only
    // that reference is dropped when the preparation fails.
    status = DMAAddressSpaceAcquire(space);
    if (status != OS_EOK) {
        ERROR("DMAAddressMappingPrepareRegisterPage: failed to reference address space %p: %u",
              (void*)space, status);
        return status;
    }

    status = DMATranslatedMappingPrepare(
        space,
        &extent,
        1,
        addressLimit,
        direction,
        NULL,
        DMAIOMMUPageDeviceRegister,
        &mapping
    );
    if (status != OS_EOK) {
        ERROR("DMAAddressMappingPrepareRegisterPage: page 0x%llx in space %p, limit 0x%llx failed: %u",
              (unsigned long long)physicalPage, (void*)space, (unsigned long long)addressLimit, status);
        DMAAddressSpaceRelease(&space);
        return status;
    }

    *mappingOut = mapping;
    return OS_EOK;
}

oserr_t
DMAAddressMappingPrepareFixed(
    _In_    DMAAddressSpace_t*    space,
    _In_    uint64_t              physicalBase,
    _In_    uint64_t              length,
    _In_    enum DMAIOMMUPageKind kind,
    _InOut_ DMAAddressMapping_t** mappingOut)
{
    DMAAddressMapping_t* mapping = NULL;
    SHMSG_t              extent = { .Address = (uintptr_t)physicalBase, .Length = (size_t)length };
    oserr_t              status;

    if (space == NULL || mappingOut == NULL || space->Mode != DMAAddressSpaceTranslated) {
        ERROR("DMAAddressMappingPrepareFixed: space %p does not translate or output %p is missing",
              (void*)space, (void*)mappingOut);
        return OS_EINVALPARAMS;
    }

    if (*mappingOut != NULL) {
        ERROR("DMAAddressMappingPrepareFixed: called with an existing mapping %p", (void*)*mappingOut);
        return OS_EBUSY;
    }

    // An extent holds pointer-sized values, which cut the range short on i386
    // when it lies above 4 GiB.
    if (extent.Address != physicalBase || extent.Length != length) {
        ERROR("DMAAddressMappingPrepareFixed: base 0x%llx or length 0x%llx does not fit in an extent",
              (unsigned long long)physicalBase, (unsigned long long)length);
        return OS_EINVALPARAMS;
    }

    // As for a buffer, the mapping holds its own space reference, and only
    // that reference is dropped when the preparation fails.
    status = DMAAddressSpaceAcquire(space);
    if (status != OS_EOK) {
        ERROR("DMAAddressMappingPrepareFixed: failed to reference address space %p: %u",
              (void*)space, status);
        return status;
    }

    status = DMATranslatedMappingPrepareFixed(space, &extent, kind, &mapping);
    if (status != OS_EOK) {
        ERROR("DMAAddressMappingPrepareFixed: base 0x%llx, length 0x%llx in space %p failed: %u",
              (unsigned long long)physicalBase, (unsigned long long)length, (void*)space, status);
        DMAAddressSpaceRelease(&space);
        return status;
    }

    *mappingOut = mapping;
    return OS_EOK;
}

oserr_t
DMAAddressMappingInstall(
    _In_ DMAAddressMapping_t* mapping)
{
    oserr_t status;

    if (mapping == NULL) {
        ERROR("DMAAddressMappingInstall: mapping install called without a mapping");
        return OS_EINVALPARAMS;
    }

    if (mapping->State != DMAAddressMappingPrepared) {
        if (mapping->State == DMAAddressMappingInstalled) {
            ERROR("DMAAddressMappingInstall: mapping %p is already installed", (void*)mapping);
            return OS_EBUSY;
        }
        ERROR("DMAAddressMappingInstall: mapping %p is in state %i and cannot be installed",
              (void*)mapping, (int)mapping->State);
        return OS_ECANCELLED;
    }

    if (mapping->Space->Mode == DMAAddressSpaceTranslated) {
        status = DMATranslatedMappingInstall(mapping);
        if (status != OS_EOK) {
            ERROR("DMAAddressMappingInstall: translated mapping %p install failed: %u", (void*)mapping, status);
        }
        return status;
    }

    // Direct ranges need no table updates or allocation. Keep the explicit
    // install step so both modes follow the same mapping lifetime.
    mapping->State = DMAAddressMappingInstalled;
    return OS_EOK;
}

const struct DMASegment*
DMAAddressMappingSegments(
    _In_  const DMAAddressMapping_t* mapping,
    _Out_ uint32_t*                  countOut)
{
    *countOut = mapping->SegmentCount;
    return mapping->Segments;
}

oserr_t
DMAAddressMappingRelease(
    _InOut_ DMAAddressMapping_t** mapping)
{
    DMAAddressMapping_t* released;
    oserr_t              status;

    if (mapping == NULL || *mapping == NULL) {
        return OS_EOK;
    }

    released = *mapping;
    if (released->Space->Mode == DMAAddressSpaceTranslated) {
        status = DMATranslatedMappingRelease(released);
        if (status != OS_EOK) {
            ERROR("DMAAddressMappingRelease: translated mapping %p release failed: %u", (void*)released, status);
            return status;
        }
    }

    // After translated cleanup succeeds, nothing in the hardware tables or
    // command queue refers to this mapping or its memory any more. Only then
    // may SHM free the backing pages and the caller forget this object.
    DMAAddressSpaceRelease(&released->Space);
    kfree(released);
    *mapping = NULL;
    return OS_EOK;
}
