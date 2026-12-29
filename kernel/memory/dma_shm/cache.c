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
 * Shared CPU cache maintenance and memory barrier helpers for DMA/SHM
 * streaming, persistent, and region mappings.
 */

#include <arch/cache.h>
#include <assert.h>
#include <os/barrier.h>

#include "private.h"

void
SHMDeviceCacheMaintainExtents(
    _In_ const SHMDeviceMapping_t* mapping,
    _In_ unsigned int              firstExtent,
    _In_ size_t                    skip,
    _In_ size_t                    length,
    _In_ void                    (*operation)(uintptr_t, size_t))
{
    size_t remaining = length;

    // Order earlier CPU stores before cache maintenance, and order finished
    // cache maintenance before device register writes or CPU reads.
    dma_mb();
    for (unsigned int i = firstExtent; remaining != 0; i++) {
        const SHMSG_t* extent;
        size_t         chunk;

        assert(i < (unsigned int)mapping->ExtentCount);
        extent = &mapping->Extents[i];
        if (skip >= extent->Length) {
            skip -= extent->Length;
            continue;
        }

        chunk = extent->Length - skip;
        if (chunk > remaining) {
            chunk = remaining;
        }

        operation(extent->Address + skip, chunk);
        remaining -= chunk;
        skip = 0;
    }
    dma_mb();
}

/**
 * @brief Widen a cache range to the whole mapped span of translated bounce
 *        storage.
 *
 * The device can reach every byte of the mapped granules, the padding after
 * the request included, and can write there without reporting it. The
 * storage is private to this mapping, idle between transfers, and used by one
 * transfer at a time, so cache work over all of it cannot drop a neighbor's
 * data. It also covers bytes left from an earlier transfer. Every other
 * mapping keeps its exact range, because its cache lines can be shared with
 * bytes the CPU is still using.
 */
static void
__CacheRange(
    _In_    const struct SHMDeviceMapping* mapping,
    _InOut_ size_t*                        offset,
    _InOut_ size_t*                        length)
{
    if (__SHMDeviceMappingIsTranslatedBounce(mapping)) {
        *offset = 0;
        *length = mapping->Stream.Bounce.MappedLength;
    }
}

void
SHMDeviceCachePrepareForDevice(
    _In_ struct SHMDeviceMapping* mapping,
    _In_ size_t                   offset,
    _In_ size_t                   length)
{
    size_t cacheOffset = offset;
    size_t cacheLength = length;

    // A non-coherent device reads RAM directly and does not see data that is
    // only in the CPU cache. For device reads, write the cached data back to
    // RAM first. For device writes, also invalidate the lines, so old cached
    // CPU data cannot later be written back over what the device wrote.
    // Uncached memory still needs a barrier, with no cache lines to maintain.
    // Bounce pages follow the cache setting of the device pool.
    if (mapping->CpuCache == SHMCpuCacheCached &&
        mapping->Context->CachePolicy == SHMDeviceCacheNonCoherent) {
        __CacheRange(mapping, &cacheOffset, &cacheLength);
        if (mapping->Direction == DMAToDevice) {
            SHMDeviceCacheMaintainExtents(mapping, 0, cacheOffset, cacheLength, ArchDataCacheClean);
        } else {
            SHMDeviceCacheMaintainExtents(mapping, 0, cacheOffset, cacheLength, ArchDataCacheCleanInvalidate);
        }
        return;
    }

    dma_mb();
}

void
SHMDeviceCompleteForCpu(
    _In_ struct SHMDeviceMapping* mapping,
    _In_ size_t                   offset,
    _In_ size_t                   length)
{
    size_t cacheOffset = offset;
    size_t cacheLength = length;

    // While the device was working, the CPU may have loaded old values of this
    // memory into its cache, for example through speculative reads. Discard
    // those cached lines for the bytes the device wrote. Mapping setup already
    // checked that these cache lines do not reach outside the mapping.
    // Translated bounce storage is discarded in full, even for zero completed
    // bytes, because the device may have written bytes it cannot report.
    if (mapping->CpuCache == SHMCpuCacheCached &&
        mapping->Context->CachePolicy == SHMDeviceCacheNonCoherent &&
        __SHMDeviceMappingWrites(mapping)) {
        __CacheRange(mapping, &cacheOffset, &cacheLength);
        SHMDeviceCacheMaintainExtents(mapping, 0, cacheOffset, cacheLength, ArchDataCacheInvalidate);
        return;
    }

    // The driver must already have confirmed that the device finished or
    // stopped. The barrier makes that check happen before the CPU reads.
    dma_mb();
}
