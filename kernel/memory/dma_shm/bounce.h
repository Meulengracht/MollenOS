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
 * Internal bounce-storage structures and helper declarations shared across
 * kernel/memory/dma_shm/.
 */

#ifndef __DMA_SHM_BOUNCE_H__
#define __DMA_SHM_BOUNCE_H__

#include <component/memory.h>
#include <os/types/dma.h>
#include <shm/buffer.h>

DECL_STRUCT(SHMDeviceContext);

/**
 * @brief Bounce mode chosen for a streaming device mapping.
 */
enum SHMDeviceBounceMode {
    SHMDeviceBounceNone = 0,
    SHMDeviceBounceDirect,
    SHMDeviceBounceTranslated
};

/**
 * @brief Sizes and placement of the bounce storage for one mapping.
 *
 * The storage is UnitCount pool allocations (units) of UnitLength bytes each,
 * every one starting on a multiple of Alignment. AllocationLength is the total,
 * which is also the length of the kernel view. The device reaches the first
 * MappedLength bytes of that view.
 */
typedef struct SHMDeviceBouncePlan {
    size_t MappedLength;
    size_t UnitLength;
    size_t UnitCount;
    size_t AllocationLength;
    size_t Alignment;
} SHMDeviceBouncePlan_t;

/**
 * @brief Why a mapping cannot use the buffer's original pages directly.
 */
enum SHMDeviceBounceReason {
    SHMDeviceBounceReasonNone = 0,
    // The pages are not whole IOMMU granules that match the range exactly.
    SHMDeviceBounceReasonPartialGranules,
    // A page lies above the highest physical address the IOMMU unit can map.
    SHMDeviceBounceReasonAbovePhysicalLimit,
    // A non-coherent device would write into cache lines that also hold bytes
    // outside the range.
    SHMDeviceBounceReasonSharedCacheLines,
    // Direct context only: the device has no address for one of the pages.
    SHMDeviceBounceReasonUnreachable,
    // Direct context only: the device segments of the pages break the
    // alignment the driver asked for.
    SHMDeviceBounceReasonBreaksAlignment
};

/**
 * @brief Kernel views and pool storage used to copy between the buffer and
 *        bounce pages.
 *
 * Bounce pages are temporary pages from the device pool that the device can
 * reach. The kernel copies data between them and the real buffer when the
 * device cannot use the buffer's own pages. SourceMapping and BounceMapping
 * are the kernel views used for that copying.
 *
 * The bounce storage is a list of units. A unit is one contiguous allocation
 * from the device pool. Units has one record per unit, in the order the kernel
 * view BounceMapping maps them. Units do not have to be next to each other in
 * physical memory. A direct bounce uses one unit for its whole storage.
 *
 * Mode is SHMDeviceBounceTranslated when the storage backs a translated bounce
 * mapping. An IOMMU maps whole granules, so the device then reaches MappedLength
 * bytes, the request rounded up to whole granules. The bytes after the request
 * are private padding. In a direct bounce (SHMDeviceBounceDirect) the device
 * reaches only the requested bytes, and MappedLength is the request length.
 *
 * Release clears SourceMapping, BounceMapping, Units and UnitCount only when
 * the piece they point to has been freed, so a failed release can be called
 * again and repeats only what is left. A unit record with Owner set to NULL is
 * already back in the pool. The other fields are never cleared. They describe
 * the storage, and a retry still reads them. It needs the view lengths to
 * unmap the views, and Mode to update the context's held bytes. All fields
 * are zero when the device uses the original buffer pages directly.
 */
typedef struct SHMDeviceBounce {
    vaddr_t                        SourceMapping;       // Kernel view of the buffer's pages.
    size_t                         SourceMappingLength;
    size_t                         SourceOffset;        // Where the range starts inside that view.
    vaddr_t                        BounceMapping;       // Kernel view of all units, in Units order.
    size_t                         BounceMappingLength; // Length of that view, the sum of all unit lengths.
    size_t                         MappedLength;        // Bytes of the storage the device can reach.
    struct SystemMemoryAllocation* Units;               // One pool allocation record per unit.
    size_t                         UnitCount;
    enum SHMCpuCachePolicy         CpuCache;            // Cache setting of the pool, the same for every unit.
    enum SHMDeviceBounceMode       Mode;                // None, direct bounce, or translated bounce.
} SHMDeviceBounce_t;

// Where the first requested byte sits in the bounce storage, as an offset
// from the start of BounceMapping. Every bounce mapping puts it at offset zero
// today. Copies and the published payload segment take the position from here
// only, so a later change can place the payload elsewhere, for example to
// bounce only the first and last granule of a large range.
static inline size_t
__SHMDeviceBouncePayloadOffset(
    _In_ const SHMDeviceBounce_t* bounce)
{
    (void)bounce;
    return 0;
}

/**
 * @brief Returns a human-readable description for a bounce reason.
 */
KERNELAPI const char* KERNELABI
SHMDeviceBounceReasonName(
    _In_ enum SHMDeviceBounceReason reason);

/**
 * @brief Plans granule-sized bounce units for a translated mapping and applies the limit.
 */
KERNELAPI oserr_t KERNELABI
SHMDeviceBouncePlanTranslated(
    _In_  size_t                 length,
    _In_  uint64_t               granularity,
    _In_  size_t                 pageSize,
    _Out_ SHMDeviceBouncePlan_t* plan);

/**
 * @brief Prepares direct bounce storage and replaces *extents with the bounce extents.
 *
 * On success, frees the previous *extents array, stores the newly allocated
 * bounce extent array in *extents, and writes its entry count to *extentCount.
 * On failure, *extents and *extentCount stay unchanged while any partially
 * allocated views or pool units stay recorded in bounce for cleanup.
 */
KERNELAPI oserr_t KERNELABI
SHMDeviceBouncePrepareDirect(
    _In_     struct SHMBuffer*                buffer,
    _In_     SHMDeviceContext_t*              context,
    _In_     size_t                           offset,
    _In_     size_t                           length,
    _In_     size_t                           pageSize,
    _In_Opt_ const struct DMAMapRequirements* requirements,
    _InOut_  SHMDeviceBounce_t*               bounce,
    _InOut_  SHMSG_t**                        extents,
    _InOut_  int*                             extentCount);

/**
 * @brief Prepares translated bounce storage, publishes zeroed pages, and replaces *extents.
 *
 * On success, frees the previous *extents array, stores the newly allocated
 * bounce extent array in *extents, and writes its entry count to *extentCount.
 * On failure, *extents and *extentCount stay unchanged while any partially
 * allocated views or pool units stay recorded in bounce for cleanup.
 */
KERNELAPI oserr_t KERNELABI
SHMDeviceBouncePrepareTranslated(
    _In_    struct SHMBuffer*            buffer,
    _In_    SHMDeviceContext_t*          context,
    _In_    size_t                       offset,
    _In_    size_t                       length,
    _In_    size_t                       pageSize,
    _In_    const SHMDeviceBouncePlan_t* plan,
    _InOut_ SHMDeviceBounce_t*           bounce,
    _InOut_ SHMSG_t**                    extents,
    _InOut_ int*                         extentCount);

/**
 * @brief Free the kernel views of the bounce storage and return its units to
 *        the device pool.
 *
 * Call only when no other cleanup and no device transfer can touch these
 * pages. The device addresses of the storage must already be removed. The
 * steps run in this order:
 * 1. Unmap the bounce view.
 * 2. Only when the bounce view is gone, return each unit to the pool. A unit
 *    that fails stays allocated and the remaining units are still returned.
 *    Returning a page that a kernel view still maps would let the next pool
 *    user share memory with this view.
 * 3. Free the unit record array, but only once every unit is back in the pool.
 *    The array is the only way to find units that are still allocated.
 * 4. Unmap the source view. This does not depend on steps 1 to 3 and always
 *    runs, also when one of them failed.
 *
 * Each field is cleared only when its step succeeds, so calling this again
 * repeats only the steps that failed. A unit is never returned twice. This is
 * also safe to call after setup stopped halfway. Units of translated bounce
 * storage stop counting in the context's held bytes as they go back.
 *
 * @param context Context of the mapping that holds the storage. It is read
 *                only for translated storage, to update the held bytes. Both
 *                callers pass the context the storage was taken for.
 * @param bounce  Bounce storage to clear. A zero-initialized record is valid
 *                and releases nothing.
 * @return OS_EOK when everything is freed, otherwise the first error in the
 *         order of the steps above. Each failed call is logged on its own.
 */
KERNELAPI oserr_t KERNELABI
SHMDeviceBounceRelease(
    _In_    SHMDeviceContext_t* context,
    _InOut_ SHMDeviceBounce_t*  bounce);

/**
 * @brief Counts bounce bytes whose units are still allocated out of the device pool.
 */
KERNELAPI size_t KERNELABI
SHMDeviceBounceBytesAllocated(
    _In_ const SHMDeviceBounce_t* bounce);

/**
 * @brief Logs a translated bounce request refused because it exceeds the size limit.
 */
KERNELAPI void KERNELABI
SHMDeviceBounceReportLimitRefusal(
    _In_ SHMDeviceContext_t*          context,
    _In_ size_t                       length,
    _In_ const SHMDeviceBouncePlan_t* plan);

/**
 * @brief Counts and logs a prepared bounce mapping (direct or translated).
 */
KERNELAPI void KERNELABI
SHMDeviceBounceReportPrepared(
    _In_ SHMDeviceContext_t*        context,
    _In_ size_t                     length,
    _In_ enum SHMDeviceBounceReason reason,
    _In_ const SHMDeviceBounce_t*   bounce);

#endif //!__DMA_SHM_BOUNCE_H__
