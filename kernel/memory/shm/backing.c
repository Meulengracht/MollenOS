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
 * Opaque backing-buffer queries and kernel view helpers implementing
 * kernel/include/shm/buffer.h. Kept free of allocation, IPC, and handle
 * creation dependencies so device mapping code and host tests can link this
 * file on its own.
 */

#include <debug.h>
#include <heap.h>
#include <limits.h>
#include <memoryspace.h>
#include <shm/buffer.h>
#include <utils/range.h>

#include "private.h"

uuid_t
SHMBufferGetID(
    _In_Opt_ const struct SHMBuffer* buffer)
{
    if (buffer == NULL) {
        return UUID_INVALID;
    }
    return buffer->ID;
}

size_t
SHMBufferGetOffset(
    _In_ const struct SHMBuffer* buffer)
{
    return buffer->Offset;
}

bool
SHMBufferUncached(
    _In_ const struct SHMBuffer* buffer)
{
    if (buffer->CpuCache == SHMCpuCacheUncached) {
        return true;
    }
    return buffer->Allocation.Owner != NULL && !buffer->Allocation.Cached;
}

enum SHMCpuCachePolicy
SHMBufferGetCachePolicy(
    _In_ const struct SHMBuffer* buffer)
{
    return SHMBufferUncached(buffer) ? SHMCpuCacheUncached : SHMCpuCacheCached;
}

bool
SHMBufferHasRegions(
    _In_ const struct SHMBuffer* buffer)
{
    return (buffer->Flags & SHM_REGIONS) != 0;
}

bool
SHMBufferIsDevicePool(
    _In_ const struct SHMBuffer* buffer)
{
    return buffer->Allocation.Owner != NULL;
}

// Walks the buffer's page list for [start, start + length) and coalesces
// physically contiguous pages into extents. A zero page address means the page
// was never committed, so return OS_EINCOMPLETE.
static oserr_t
__GatherExtents(
    _In_  const paddr_t* pages,
    _In_  size_t         start,
    _In_  size_t         length,
    _In_  size_t         pageSize,
    _Out_ SHMSG_t*       extents,
    _Out_ int*           countOut)
{
    size_t  page = start / pageSize;
    size_t  pageOffset = start % pageSize;
    size_t  remaining = length;
    size_t  chunk;
    paddr_t address;
    int     count = 0;

    while (remaining != 0) {
        // SHM uses address zero for a page that was never allocated.
        if (pages[page] == 0) {
            return OS_EINCOMPLETE;
        }

        address = pages[page] + pageOffset;
        chunk = pageSize - pageOffset;
        if (chunk > remaining) {
            chunk = remaining;
        }

        if (count != 0 && extents[count - 1].Address + extents[count - 1].Length == address) {
            extents[count - 1].Length += chunk;
        } else {
            extents[count] = (SHMSG_t){ .Address = address, .Length = chunk };
            count++;
        }

        remaining -= chunk;
        pageOffset = 0;
        page++;
    }

    *countOut = count;
    return OS_EOK;
}

// Validates that [offset, offset + length) lies inside buffer and that the
// resulting page span fits inside buffer->Pages without size_t overflow.
static oserr_t
__ValidateBufferRange(
    _In_  const struct SHMBuffer* buffer,
    _In_  size_t                  offset,
    _In_  size_t                  length,
    _In_  size_t                  pageSize,
    _In_  const char*             caller,
    _Out_ size_t*                 startOut,
    _Out_ size_t*                 startOffsetOut,
    _Out_ size_t*                 pageCountOut)
{
    size_t start;
    size_t startOffset;
    size_t startPage;
    size_t pageCount;

    if (offset > SIZE_MAX - buffer->Offset) {
        ERROR("%s: buffer %u offset %zu overflows base offset %zu",
              caller, buffer->ID, offset, buffer->Offset);
        return OS_EOVERFLOW;
    }

    if (!RangeContains(0, buffer->Length, offset, length)) {
        ERROR("%s: buffer %u range [%zu, +%zu) exceeds buffer length %zu",
              caller, buffer->ID, offset, length, buffer->Length);
        return OS_EINVALPARAMS;
    }

    start = buffer->Offset + offset;
    startOffset = start % pageSize;
    if (startOffset > SIZE_MAX - length ||
        startOffset + length > SIZE_MAX - (pageSize - 1)) {
        ERROR("%s: buffer %u page span for offset %zu, length %zu overflows",
              caller, buffer->ID, offset, length);
        return OS_EOVERFLOW;
    }

    startPage = start / pageSize;
    pageCount = DIVUP(startOffset + length, pageSize);
    if (buffer->PageCount < 0 ||
        startPage > (size_t)buffer->PageCount ||
        pageCount > (size_t)buffer->PageCount - startPage) {
        ERROR("%s: buffer %u page span [%zu, +%zu) exceeds page count %d",
              caller, buffer->ID, startPage, pageCount, buffer->PageCount);
        return OS_EINVALPARAMS;
    }

    *startOut = start;
    *startOffsetOut = startOffset;
    *pageCountOut = pageCount;
    return OS_EOK;
}

oserr_t
SHMBufferGatherExtents(
    _In_  struct SHMBuffer* buffer,
    _In_  size_t            offset,
    _In_  size_t            length,
    _Out_ SHMSG_t**         extentsOut,
    _Out_ int*              countOut)
{
    size_t   pageSize;
    size_t   start;
    size_t   startOffset;
    size_t   pageCount;
    SHMSG_t* extents;
    int      count = 0;
    oserr_t  status;

    if (buffer == NULL || length == 0 || extentsOut == NULL || countOut == NULL) {
        ERROR("SHMBufferGatherExtents: invalid arguments (buffer=%p, length=%zu)",
              buffer, length);
        return OS_EINVALPARAMS;
    }

    pageSize = GetMemorySpacePageSize();
    status = __ValidateBufferRange(
        buffer,
        offset,
        length,
        pageSize,
        __func__,
        &start,
        &startOffset,
        &pageCount
    );
    if (status != OS_EOK) {
        return status;
    }

    if (pageCount > (size_t)INT_MAX || pageCount > SIZE_MAX / sizeof(SHMSG_t)) {
        ERROR("SHMBufferGatherExtents: extent array for %zu pages overflows", pageCount);
        return OS_EOVERFLOW;
    }

    extents = kmalloc(pageCount * sizeof(SHMSG_t));
    if (extents == NULL) {
        ERROR("SHMBufferGatherExtents: failed to allocate %zu extents for buffer %u", pageCount, buffer->ID);
        return OS_EOOM;
    }

    MutexLock(&buffer->Mutex);
    status = __GatherExtents(
        buffer->Pages,
        start,
        length,
        pageSize,
        extents,
        &count
    );
    MutexUnlock(&buffer->Mutex);
    if (status != OS_EOK) {
        WARNING("SHMBufferGatherExtents: buffer %u offset %zu, length %zu has unallocated pages: %u",
                buffer->ID, offset, length, status);
        kfree(extents);
        return status;
    }

    *extentsOut = extents;
    *countOut = count;
    return OS_EOK;
}

oserr_t
SHMBufferMapKernelView(
    _In_  struct SHMBuffer* buffer,
    _In_  size_t            offset,
    _In_  size_t            length,
    _Out_ vaddr_t*          mappingOut,
    _Out_ size_t*           mappingLengthOut,
    _Out_ size_t*           startOffsetOut)
{
    size_t       pageSize;
    size_t       start;
    size_t       startOffset;
    size_t       pageCount;
    size_t       mappingLength;
    unsigned int flags = MAPPING_COMMIT | MAPPING_PERSISTENT;
    vaddr_t      mapping = 0;
    oserr_t      status;

    if (buffer == NULL || length == 0 ||
        mappingOut == NULL || mappingLengthOut == NULL || startOffsetOut == NULL) {
        ERROR("SHMBufferMapKernelView: invalid arguments (buffer=%p, length=%zu)",
              buffer, length);
        return OS_EINVALPARAMS;
    }

    pageSize = GetMemorySpacePageSize();
    status = __ValidateBufferRange(
        buffer,
        offset,
        length,
        pageSize,
        __func__,
        &start,
        &startOffset,
        &pageCount
    );
    if (status != OS_EOK) {
        return status;
    }

    // Use the same cache setting as the buffer's other views. Mixed settings
    // on the same pages can make views see different data.
    if (SHMBufferUncached(buffer)) {
        flags |= MAPPING_NOCACHE;
    }

    mappingLength = pageCount * pageSize;

    status = MemorySpaceMap(
        GetCurrentMemorySpace(),
        &(struct MemorySpaceMapOptions) {
            .SHMTag = buffer->ID,
            .Pages = &buffer->Pages[start / pageSize],
            .Length = mappingLength,
            .Mask = __MASK,
            .Flags = flags,
            .PlacementFlags = MAPPING_PHYSICAL_FIXED | MAPPING_VIRTUAL_GLOBAL
        },
        &mapping
    );
    if (status != OS_EOK) {
        ERROR("SHMBufferMapKernelView: MemorySpaceMap buffer %u, length %zu failed: %u",
              buffer->ID, mappingLength, status);
        return status;
    }

    *mappingOut = mapping;
    *mappingLengthOut = mappingLength;
    *startOffsetOut = startOffset;
    return OS_EOK;
}
