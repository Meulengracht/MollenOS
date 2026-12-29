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
 * Bounce storage planning, pool allocation, kernel view mapping, extent
 * construction, release, and usage reporting for SHM device mappings.
 */

//#define __TRACE

#include "private.h"
#include <arch/cache.h>
#include <debug.h>
#include <heap.h>
#include <limits.h>
#include <machine.h>
#include <memoryspace.h>
#include <os/barrier.h>
#include <string.h>

const char*
SHMDeviceBounceReasonName(
    _In_ enum SHMDeviceBounceReason reason)
{
    switch (reason) {
        case SHMDeviceBounceReasonPartialGranules:
            return "is not whole granules";
        case SHMDeviceBounceReasonAbovePhysicalLimit:
            return "lies above the physical limit";
        case SHMDeviceBounceReasonSharedCacheLines:
            return "shares cache lines";
        case SHMDeviceBounceReasonUnreachable:
            return "is not reachable by the device";
        case SHMDeviceBounceReasonBreaksAlignment:
            return "breaks the device alignment";
        default:
            return "needs no bounce";
    }
}

// Plans one contiguous bounce unit for a direct (non-IOMMU) mapping.
static oserr_t
__PlanDirectBounce(
    _In_     size_t                           length,
    _In_     size_t                           pageSize,
    _In_Opt_ const struct DMAMapRequirements* requirements,
    _Out_    SHMDeviceBouncePlan_t*           plan)
{
    uint64_t alignment = requirements != NULL ? requirements->AddressAlignment : 0;

    if (alignment > SIZE_MAX) {
        WARNING("__PlanDirectBounce: alignment %llu is too large", (unsigned long long)alignment);
        return OS_ENOTSUPPORTED;
    }

    if (length > SIZE_MAX - (pageSize - 1)) {
        WARNING("__PlanDirectBounce: length %zu cannot be rounded up to pages of %zu", length, pageSize);
        return OS_EOVERFLOW;
    }

    plan->MappedLength = length;
    plan->UnitLength = DIVUP(length, pageSize) * pageSize;
    plan->UnitCount = 1;
    plan->AllocationLength = plan->UnitLength;
    plan->Alignment = (size_t)alignment;
    return OS_EOK;
}

oserr_t
SHMDeviceBouncePlanTranslated(
    _In_  size_t                 length,
    _In_  uint64_t               granularity,
    _In_  size_t                 pageSize,
    _Out_ SHMDeviceBouncePlan_t* plan)
{
    size_t granule;
    size_t unit;
    size_t unitCount;

    if (granularity > SIZE_MAX) {
        WARNING("SHMDeviceBouncePlanTranslated: granule %llu does not fit in size_t", (unsigned long long)granularity);
        return OS_ENOTSUPPORTED;
    }

    granule = (size_t)granularity;
    if (length > SIZE_MAX - (granule - 1)) {
        WARNING("SHMDeviceBouncePlanTranslated: length %zu cannot be rounded up to granules of %zu", length, granule);
        return OS_EOVERFLOW;
    }

    // A request above the limit is a normal result for the caller. It is not
    // logged here, because the caller reports it once per context.
    plan->MappedLength = DIVUP(length, granule) * granule;
    if (plan->MappedLength > SHM_DEVICE_TRANSLATED_BOUNCE_LIMIT) {
        return OS_EBUFFER;
    }

    unit = granule > pageSize ? granule : pageSize;
    if (length > SIZE_MAX - (unit - 1)) {
        WARNING("SHMDeviceBouncePlanTranslated: length %zu cannot be rounded up to units of %zu", length, unit);
        return OS_EOVERFLOW;
    }

    unitCount = DIVUP(length, unit);
    if (unitCount > SIZE_MAX / unit) {
        WARNING("SHMDeviceBouncePlanTranslated: %zu units of %zu bytes do not fit in size_t", unitCount, unit);
        return OS_EOVERFLOW;
    }

    plan->UnitLength = unit;
    plan->UnitCount = unitCount;
    plan->AllocationLength = unitCount * unit;
    plan->Alignment = unit;
    return OS_EOK;
}

// Map the buffer's pages into kernel memory for copying. The process can remove
// its own view while the device still uses it, so this kernel view stays valid
// until the device mapping is released.
static oserr_t
__MapSourceView(
    _In_    struct SHMBuffer*  buffer,
    _In_    size_t             offset,
    _In_    size_t             length,
    _InOut_ SHMDeviceBounce_t* bounce)
{
    return SHMBufferMapKernelView(
        buffer,
        offset,
        length,
        &bounce->SourceMapping,
        &bounce->SourceMappingLength,
        &bounce->SourceOffset
    );
}

// Log a failed pool allocation of a bounce unit. A translated request that
// finds the pool full (OS_EOOM) is a normal result for the caller: log the
// first shortage as a warning and trace later ones. Direct bounce and other
// pool errors are logged as errors every time.
static void
__ReportPoolFailure(
    _In_ SHMDeviceContext_t*          context,
    _In_ const SHMDeviceBouncePlan_t* plan,
    _In_ const SHMDeviceBounce_t*     bounce,
    _In_ size_t                       unit,
    _In_ oserr_t                      status)
{
    if (status != OS_EOOM || bounce->Mode != SHMDeviceBounceTranslated) {
        ERROR("__TakeBounceUnits: context %p SystemMemoryAllocateDevice unit %zu of %zu, length %zu failed: %u",
              context, unit, plan->UnitCount, plan->UnitLength, status);
        return;
    }

    if (SHMDeviceContextCountBouncePoolShortage(context)) {
        WARNING("__TakeBounceUnits: context %p has no pool storage for translated bounce unit %zu of %zu, length %zu. "
                "Later shortages on this context are only traced",
                context, unit, plan->UnitCount, plan->UnitLength);
        return;
    }

    TRACE("__TakeBounceUnits: context %p has no pool storage for translated bounce unit %zu of %zu, length %zu",
          context, unit, plan->UnitCount, plan->UnitLength);
}

// Take the planned bounce units from the device pool. Each unit is recorded as
// soon as it is taken so SHMDeviceBounceRelease can undo partial allocation.
static oserr_t
__TakeBounceUnits(
    _In_    SHMDeviceContext_t*          context,
    _In_    const SHMDeviceBouncePlan_t* plan,
    _InOut_ SHMDeviceBounce_t*           bounce)
{
    size_t  recordBytes;
    size_t  taken;
    oserr_t status = OS_EOK;

    if (plan->UnitCount > SIZE_MAX / sizeof(struct SystemMemoryAllocation)) {
        ERROR("__TakeBounceUnits: a record array for %zu units is too large", plan->UnitCount);
        return OS_EOVERFLOW;
    }

    recordBytes = plan->UnitCount * sizeof(struct SystemMemoryAllocation);
    bounce->Units = kmalloc(recordBytes);
    if (bounce->Units == NULL) {
        ERROR("__TakeBounceUnits: failed to allocate records for %zu units", plan->UnitCount);
        return OS_EOOM;
    }

    // The pool requires zeroed records, and release skips zeroed ones.
    memset(bounce->Units, 0, recordBytes);
    bounce->UnitCount = plan->UnitCount;
    for (taken = 0; taken < plan->UnitCount; taken++) {
        status = SystemMemoryAllocateDevice(
            &GetMachine()->PhysicalMemory,
            plan->UnitLength,
            plan->Alignment,
            0,
            &bounce->Units[taken]
        );
        if (status != OS_EOK) {
            __ReportPoolFailure(context, plan, bounce, taken, status);
            break;
        }
    }

    if (bounce->Mode == SHMDeviceBounceTranslated) {
        SHMDeviceContextAddBounceStorage(context, taken * plan->UnitLength);
    }
    if (status != OS_EOK) {
        return status;
    }

    // Every unit comes from the same pool and shares its cache setting.
    bounce->CpuCache = bounce->Units[0].Cached ? SHMCpuCacheCached : SHMCpuCacheUncached;
    return OS_EOK;
}

// Make the zeroed bounce storage visible to the device before any translation
// to it exists. Covers every unit in full, padding included.
static void
__PublishBounceStorage(
    _In_ const SHMDeviceContext_t* context,
    _In_ const SHMDeviceBounce_t*  bounce)
{
    if (bounce->CpuCache == SHMCpuCacheCached && context->CachePolicy == SHMDeviceCacheNonCoherent) {
        for (size_t i = 0; i < bounce->UnitCount; i++) {
            ArchDataCacheCleanInvalidate(bounce->Units[i].PhysicalBase, bounce->Units[i].Length);
        }
    }
    dma_mb();
}

// Map every bounce unit into one kernel view in record order. MAPPING_CLEAN zeroes it
// first, so a device cannot read data left by an earlier user.
static oserr_t
__MapBounceView(
    _In_    const SHMDeviceBouncePlan_t* plan,
    _In_    size_t                       pageSize,
    _InOut_ SHMDeviceBounce_t*           bounce)
{
    paddr_t*     pages;
    size_t       pageCount = plan->AllocationLength / pageSize;
    size_t       unitPages = plan->UnitLength / pageSize;
    unsigned int flags = MAPPING_COMMIT | MAPPING_PERSISTENT | MAPPING_CLEAN;
    oserr_t      status;

    if (pageCount > SIZE_MAX / sizeof(paddr_t)) {
        ERROR("__MapBounceView: a list of %zu pages is too large", pageCount);
        return OS_EOVERFLOW;
    }

    pages = kmalloc(pageCount * sizeof(paddr_t));
    if (pages == NULL) {
        ERROR("__MapBounceView: failed to allocate a list of %zu pages", pageCount);
        return OS_EOOM;
    }

    for (size_t i = 0; i < pageCount; i++) {
        const struct SystemMemoryAllocation* unit = &bounce->Units[i / unitPages];

        pages[i] = unit->PhysicalBase + ((paddr_t)(i % unitPages) * pageSize);
    }

    if (bounce->CpuCache == SHMCpuCacheUncached) {
        flags |= MAPPING_NOCACHE;
    }

    status = MemorySpaceMap(
        GetCurrentMemorySpace(),
        &(struct MemorySpaceMapOptions) {
            .Pages = pages,
            .Length = plan->AllocationLength,
            .Mask = __MASK,
            .Flags = flags,
            .PlacementFlags = MAPPING_PHYSICAL_FIXED | MAPPING_VIRTUAL_GLOBAL
        },
        &bounce->BounceMapping
    );
    kfree(pages);
    if (status != OS_EOK) {
        ERROR("__MapBounceView: MemorySpaceMap %zu units, length %zu failed: %u",
              plan->UnitCount, plan->AllocationLength, status);
        return status;
    }
    bounce->BounceMappingLength = plan->AllocationLength;
    return OS_EOK;
}

// Replace the source extents with extents covering the bounce storage.
static oserr_t
__UseBounceExtents(
    _In_    const SHMDeviceBouncePlan_t* plan,
    _InOut_ SHMDeviceBounce_t*           bounce,
    _InOut_ SHMSG_t**                    extents,
    _InOut_ int*                         extentCount)
{
    SHMSG_t* newExtents;
    size_t   remaining = plan->MappedLength;
    int      count = 0;

    if (bounce->UnitCount > INT_MAX || bounce->UnitCount > SIZE_MAX / sizeof(SHMSG_t)) {
        ERROR("__UseBounceExtents: %zu units are too many extents", bounce->UnitCount);
        return OS_EOVERFLOW;
    }

    newExtents = kmalloc(bounce->UnitCount * sizeof(SHMSG_t));
    if (newExtents == NULL) {
        ERROR("__UseBounceExtents: failed to allocate %zu extents", bounce->UnitCount);
        return OS_EOOM;
    }

    for (size_t i = 0; i < bounce->UnitCount && remaining != 0; i++) {
        const struct SystemMemoryAllocation* unit = &bounce->Units[i];
        size_t                               chunk = unit->Length < remaining ? unit->Length : remaining;

        if (count != 0 && newExtents[count - 1].Address + newExtents[count - 1].Length == unit->PhysicalBase) {
            newExtents[count - 1].Length += chunk;
        } else {
            newExtents[count] = (SHMSG_t){ .Address = unit->PhysicalBase, .Length = chunk };
            count++;
        }
        remaining -= chunk;
    }

    kfree(*extents);
    *extents = newExtents;
    *extentCount = count;
    bounce->MappedLength = plan->MappedLength;
    return OS_EOK;
}

oserr_t
SHMDeviceBouncePrepareDirect(
    _In_     struct SHMBuffer*                buffer,
    _In_     SHMDeviceContext_t*              context,
    _In_     size_t                           offset,
    _In_     size_t                           length,
    _In_     size_t                           pageSize,
    _In_Opt_ const struct DMAMapRequirements* requirements,
    _InOut_  SHMDeviceBounce_t*               bounce,
    _InOut_  SHMSG_t**                        extents,
    _InOut_  int*                             extentCount)
{
    SHMDeviceBouncePlan_t plan = { 0 };
    oserr_t               status;

    bounce->Mode = SHMDeviceBounceDirect;
    status = __PlanDirectBounce(length, pageSize, requirements, &plan);
    if (status != OS_EOK) {
        return status;
    }

    status = __MapSourceView(buffer, offset, length, bounce);
    if (status != OS_EOK) {
        return status;
    }

    status = __TakeBounceUnits(context, &plan, bounce);
    if (status != OS_EOK) {
        return status;
    }

    status = __MapBounceView(&plan, pageSize, bounce);
    if (status != OS_EOK) {
        return status;
    }
    return __UseBounceExtents(&plan, bounce, extents, extentCount);
}

oserr_t
SHMDeviceBouncePrepareTranslated(
    _In_    struct SHMBuffer*            buffer,
    _In_    SHMDeviceContext_t*          context,
    _In_    size_t                       offset,
    _In_    size_t                       length,
    _In_    size_t                       pageSize,
    _In_    const SHMDeviceBouncePlan_t* plan,
    _InOut_ SHMDeviceBounce_t*           bounce,
    _InOut_ SHMSG_t**                    extents,
    _InOut_ int*                         extentCount)
{
    oserr_t status;

    bounce->Mode = SHMDeviceBounceTranslated;
    status = __MapSourceView(buffer, offset, length, bounce);
    if (status != OS_EOK) {
        return status;
    }

    status = __TakeBounceUnits(context, plan, bounce);
    if (status != OS_EOK) {
        return status;
    }

    status = __MapBounceView(plan, pageSize, bounce);
    if (status != OS_EOK) {
        return status;
    }
    __PublishBounceStorage(context, bounce);

    return __UseBounceExtents(plan, bounce, extents, extentCount);
}

// Remove a kernel view and clear its address, but only when the unmap works.
// The views use MAPPING_PERSISTENT, so unmapping them never frees the pages
// behind them. Pool units are given back separately.
static oserr_t
__UnmapKernelView(
    _InOut_ vaddr_t*    view,
    _In_    size_t      length,
    _In_    const char* name)
{
    oserr_t status;

    if (*view == 0) {
        return OS_EOK;
    }

    status = MemorySpaceUnmap(GetDomainMemorySpace(), *view, length);
    if (status != OS_EOK) {
        ERROR("SHMDeviceBounceRelease: MemorySpaceUnmap %s view %p, length %zu failed: %u",
              name, (void*)*view, length, status);
        return status;
    }
    *view = 0;
    return OS_EOK;
}

// Give every unit that is still allocated back to the pool. A unit that fails
// keeps its record, and the loop goes on with the next one, so one bad unit
// does not hold back the others. A released record is zeroed by the pool, so a
// retry skips it and never returns the same pages twice. Only the units that
// went back stop counting as held translated bounce storage.
static oserr_t
__ReturnBounceUnits(
    _In_    SHMDeviceContext_t* context,
    _InOut_ SHMDeviceBounce_t*  bounce)
{
    size_t  returned = 0;
    oserr_t firstError = OS_EOK;
    oserr_t status;

    for (size_t i = 0; i < bounce->UnitCount; i++) {
        struct SystemMemoryAllocation* unit = &bounce->Units[i];
        paddr_t                        base = unit->PhysicalBase;
        size_t                         length = unit->Length;

        if (unit->Owner == NULL) {
            continue;
        }

        status = SystemMemoryReleaseAllocation(unit);
        if (status != OS_EOK) {
            ERROR("SHMDeviceBounceRelease: SystemMemoryReleaseAllocation unit %zu of %zu (base %llx, length %zu) failed: %u",
                  i, bounce->UnitCount, (unsigned long long)base, length, status);
            if (firstError == OS_EOK) {
                firstError = status;
            }
            continue;
        }
        returned += length;
    }

    if (bounce->Mode == SHMDeviceBounceTranslated) {
        SHMDeviceContextRemoveBounceStorage(context, returned);
    }
    return firstError;
}

// Free the pool side of the bounce storage: the bounce view, then the units,
// then the unit record array. Each step runs only when the one before it
// succeeded, and the first failure is returned.
static oserr_t
__ReleaseBounceStorage(
    _In_    SHMDeviceContext_t* context,
    _InOut_ SHMDeviceBounce_t*  bounce)
{
    oserr_t status;

    // The bounce view must be gone before any unit goes back to the pool. If
    // it stays mapped, the units stay allocated as well.
    status = __UnmapKernelView(
        &bounce->BounceMapping,
        bounce->BounceMappingLength,
        "bounce"
    );
    if (status != OS_EOK) {
        return status;
    }

    status = __ReturnBounceUnits(context, bounce);
    if (status != OS_EOK) {
        return status;
    }

    // The record array is the only way to find units that are still
    // allocated, so it is freed only now that all of them are back.
    if (bounce->Units != NULL) {
        kfree(bounce->Units);
        bounce->Units = NULL;
        bounce->UnitCount = 0;
    }
    return OS_EOK;
}

oserr_t
SHMDeviceBounceRelease(
    _In_    SHMDeviceContext_t* context,
    _InOut_ SHMDeviceBounce_t*  bounce)
{
    oserr_t status;
    oserr_t sourceStatus;

    // The source view maps the client's pages, not pool pages, so it is
    // removed whatever happened to the bounce storage. When both fail, the
    // storage error is returned because it came first. The source view
    // failure is still logged by __UnmapKernelView.
    status = __ReleaseBounceStorage(context, bounce);
    sourceStatus = __UnmapKernelView(
        &bounce->SourceMapping,
        bounce->SourceMappingLength,
        "source"
    );
    if (status != OS_EOK) {
        return status;
    }
    return sourceStatus;
}

size_t
SHMDeviceBounceBytesAllocated(
    _In_ const SHMDeviceBounce_t* bounce)
{
    size_t bytes = 0;

    for (size_t i = 0; i < bounce->UnitCount; i++) {
        if (bounce->Units[i].Owner != NULL) {
            bytes += bounce->Units[i].Length;
        }
    }
    return bytes;
}

void
SHMDeviceBounceReportLimitRefusal(
    _In_ SHMDeviceContext_t*          context,
    _In_ size_t                       length,
    _In_ const SHMDeviceBouncePlan_t* plan)
{
    if (SHMDeviceContextCountBounceLimitRefusal(context)) {
        WARNING("SHMDeviceBounceReportLimitRefusal: context %p length %zu maps to %zu bytes, above the bounce limit of %u. "
                "Later refusals on this context are only traced",
                context, length, plan->MappedLength, (unsigned int)SHM_DEVICE_TRANSLATED_BOUNCE_LIMIT);
        return;
    }

    TRACE("SHMDeviceBounceReportLimitRefusal: context %p length %zu maps to %zu bytes, above the bounce limit of %u",
          context, length, plan->MappedLength, (unsigned int)SHM_DEVICE_TRANSLATED_BOUNCE_LIMIT);
}

static void
__ReportTranslatedBounce(
    _In_ SHMDeviceContext_t*        context,
    _In_ size_t                     length,
    _In_ enum SHMDeviceBounceReason reason,
    _In_ const SHMDeviceBounce_t*   bounce)
{
    if (SHMDeviceContextCountBounceMapping(context)) {
        WARNING("SHMDeviceMappingPrepare: context %p copies a range that %s through translated bounce storage: "
                "length %zu, granule %llu, mapped %zu. Later copies on this context are only traced",
                context, SHMDeviceBounceReasonName(reason), length,
                (unsigned long long)DMAAddressSpaceGetGranularity(context->AddressSpace),
                bounce->MappedLength);
        return;
    }

    TRACE("SHMDeviceMappingPrepare: context %p copies a range that %s through translated bounce storage: "
          "length %zu, granule %llu, mapped %zu",
          context, SHMDeviceBounceReasonName(reason), length,
          (unsigned long long)DMAAddressSpaceGetGranularity(context->AddressSpace),
          bounce->MappedLength);
}

static void
__ReportDirectBounce(
    _In_ SHMDeviceContext_t*        context,
    _In_ enum SHMDeviceBounceReason reason)
{
    // A kernel log line holds at most 127 characters. The longest reason
    // still fits with a 64-bit pointer and limit.
    if (SHMDeviceContextCountDirectBounceMapping(context)) {
        WARNING("SHMDeviceMappingPrepare: context %p bounces: range %s, limit 0x%llx",
                context, SHMDeviceBounceReasonName(reason),
                (unsigned long long)context->AddressLimit);
        return;
    }

    TRACE("SHMDeviceMappingPrepare: context %p bounces: range %s",
          context, SHMDeviceBounceReasonName(reason));
}

void
SHMDeviceBounceReportPrepared(
    _In_ SHMDeviceContext_t*        context,
    _In_ size_t                     length,
    _In_ enum SHMDeviceBounceReason reason,
    _In_ const SHMDeviceBounce_t*   bounce)
{
    if (bounce->Mode == SHMDeviceBounceTranslated) {
        __ReportTranslatedBounce(context, length, reason, bounce);
    } else if (bounce->Mode == SHMDeviceBounceDirect) {
        __ReportDirectBounce(context, reason);
    }
}
