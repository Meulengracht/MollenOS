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
 * Process attachment, virtual mapping, page commit, and scatter-gather list
 * queries for shared-memory buffers and restricted views.
 */

//#define __TRACE

#define __need_minmax
#include <debug.h>
#include <handles/global.h>
#include <handles/handle.h>
#include <limits.h>
#include <shm/shm.h>
#include <shm/view.h>

#include "private.h"

// Cuts a length at the end of the buffer. The caller must check that offset is
// below the length of the buffer, or the subtraction wraps around.
static size_t
__ClampLength(
    _In_ struct SHMBuffer* shmBuffer,
    _In_ size_t            offset,
    _In_ size_t            length)
{
    return MIN(length, (shmBuffer->Length - offset));
}

oserr_t
SHMAttach(
    _In_  uuid_t       shmID,
    _Out_ SHMHandle_t* handle)
{
    SHMReference_t source;
    oserr_t        status;

    if (handle == NULL) {
        return OS_EINVALPARAMS;
    }

    status = SHMResolve(shmID, &source);
    if (status != OS_EOK) {
        return status;
    }

    if (source.Buffer->Flags & SHM_PRIVATE) {
        status = AreMemorySpacesRelated(source.Buffer->Owner, GetCurrentMemorySpace());
        if (status != OS_EOK) {
            ReleaseGlobalHandleChecked(source.GlobalHandleID, __func__);
            return OS_EPERMISSIONS;
        }
    }

    status = AcquireHandle(shmID, source.Type, NULL);
    if (status == OS_EOK) {
        SHMConstructHandle(handle, shmID, source.Length, 0, 0, NULL);
    }

    ReleaseGlobalHandleChecked(source.GlobalHandleID, __func__);
    return status;
}

oserr_t
SHMDetach(
    _InOut_ SHMHandle_t* handle)
{
    oserr_t status;

    if (handle == NULL) {
        return OS_EINVALPARAMS;
    }

    if (handle->ID != UUID_INVALID) {
        status = SHMViewCleanup(handle->ID);
        if (status != OS_EOK) {
            return status;
        }
    }

    if (handle->Buffer != NULL) {
        status = SHMUnmap(handle, (vaddr_t)handle->Buffer, handle->Length);
        if (status != OS_EOK) {
            return status;
        }
    }

    // Clear the handle only after its reference has been released.
    if (handle->ID != UUID_INVALID) {
        status = DestroyHandle(handle->ID);
        if (status != OS_EOK && status != OS_EINCOMPLETE) {
            return status;
        }
        handle->ID = UUID_INVALID;
    }
    return OS_EOK;
}

static unsigned int
__RecalculateFlags(
    _In_ const struct SHMBuffer* shmBuffer,
    _In_ unsigned int            accessFlags)
{
    // All mappings must use MAPPING_USERSPACE and MAPPING_PERSISTENT so the
    // virtual memory system leaves the physical pages allocated until the SHM
    // buffer is freed.
    unsigned int flags = MAPPING_USERSPACE | MAPPING_PERSISTENT;

    // Views of the same pages must use the same cache settings to avoid
    // inconsistent data.
    if (SHMBufferUncached(shmBuffer)) {
        flags |= MAPPING_NOCACHE;
    }

    // Handle access modifiers last.
    if (!(accessFlags & SHM_ACCESS_WRITE)) {
        flags |= MAPPING_READONLY;
    }
    if (accessFlags & SHM_ACCESS_EXECUTE) {
        flags |= MAPPING_EXECUTABLE;
    }
    return flags;
}

static oserr_t
__UpdateMapping(
    _In_ struct SHMBuffer* shmBuffer,
    _In_ SHMHandle_t*      handle,
    _In_ size_t            length,
    _In_ unsigned int      flags)
{
    size_t  pageSize  = GetMemorySpacePageSize();
    size_t  pageCount = DIVUP(length, pageSize);
    size_t  pageIndex = (shmBuffer->Offset + handle->Offset) / pageSize;
    oserr_t oserr;

    // The mapping goes to the fixed address in the caller's handle.
    if (!MemorySpaceIsUserRange((uintptr_t)handle->Buffer, length)) {
        return OS_EINVALPARAMS;
    }

    // Allocate missing pages for MAPPING_PHYSICAL_FIXED only when
    // SHM_ACCESS_COMMIT is set.
    if (flags & SHM_ACCESS_COMMIT) {
        oserr = SHMEnsurePhysicalPages(shmBuffer, (int)pageIndex, (int)pageCount);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }

    return MemorySpaceMap(
        GetCurrentMemorySpace(),
        &(struct MemorySpaceMapOptions) {
            .SHMTag = shmBuffer->ID,
            .VirtualStart = (vaddr_t)handle->Buffer,
            .Pages = &shmBuffer->Pages[0],
            .Length = length,
            .Mask = __MASK,
            .Flags = __RecalculateFlags(shmBuffer, flags),
            .PlacementFlags = MAPPING_PHYSICAL_FIXED | MAPPING_VIRTUAL_FIXED
        },
        (vaddr_t*)&handle->Buffer
    );
}

static oserr_t
__CreateMapping(
    _In_  struct SHMBuffer* shmBuffer,
    _In_  size_t            offset,
    _In_  size_t            length,
    _In_  unsigned int      flags,
    _Out_ void**            mappingOut)
{
    size_t       pageSize     = GetMemorySpacePageSize();
    size_t       actualOffset = shmBuffer->Offset + offset;
    size_t       pageIndex    = actualOffset / pageSize;
    size_t       pageCount    = DIVUP(length + (actualOffset % pageSize), pageSize);
    unsigned int mapFlags     = __RecalculateFlags(shmBuffer, flags);
    oserr_t      oserr;

    TRACE("__CreateMapping(length=0x%zx, index=0x%zx, count=0x%zx)", length, pageIndex, pageCount);

    // pageIndex must refer to a page in the buffer.
    if (pageIndex >= (size_t)shmBuffer->PageCount) {
        return OS_EINVALPARAMS;
    }

    // Allocate missing pages for MAPPING_PHYSICAL_FIXED only when
    // SHM_ACCESS_COMMIT is set.
    if (flags & SHM_ACCESS_COMMIT) {
        oserr = SHMEnsurePhysicalPages(shmBuffer, (int)pageIndex, (int)pageCount);
        if (oserr != OS_EOK) {
            return oserr;
        }

        // Every page of the range has memory now, so attach the pages at once.
        // Without this flag each page is attached when it is touched. That fault
        // counts from the first page of the buffer, so a mapping that starts at a
        // later page would get the wrong one.
        mapFlags |= MAPPING_COMMIT;
    }

    return MemorySpaceMap(
        GetCurrentMemorySpace(),
        &(struct MemorySpaceMapOptions) {
            .SHMTag = shmBuffer->ID,
            .Pages = &shmBuffer->Pages[pageIndex],
            // Include the offset within the first page in the mapping length.
            // A 32-byte range at 0xFFF0 crosses a page boundary, so the
            // mapping must cover both pages.
            .Length = (length + (actualOffset % pageSize)),
            .Mask = __MASK,
            .Flags = mapFlags,
            .PlacementFlags = MAPPING_PHYSICAL_FIXED | MAPPING_VIRTUAL_PROCESS
        },
        (vaddr_t*)mappingOut
    );
}

static oserr_t
__UnmapBuffer(
    _InOut_ SHMHandle_t* handle,
    _In_    vaddr_t      address,
    _In_    size_t       length)
{
    oserr_t oserr;

    oserr = MemorySpaceUnmap(
        GetCurrentMemorySpace(),
        address,
        length
    );
    if (oserr != OS_EOK) {
        // OS_EINCOMPLETE means part of the original mapping was unmapped.
        // Return it to the caller without clearing the handle.
        return oserr;
    }

    handle->Buffer = NULL;
    handle->Offset = 0;
    handle->Length = 0;
    return OS_EOK;
}

oserr_t
SHMMap(
    _InOut_ SHMHandle_t* handle,
    _In_    size_t       offset,
    _In_    size_t       length,
    _In_    unsigned int flags)
{
    SHMReference_t    source;
    struct SHMBuffer* shmBuffer;
    oserr_t           oserr;
    oserr_t           cleanupStatus;
    void*             mapping;
    size_t            clampedLength;

    TRACE("SHMMap(offset=0x%zx, length=0x%zx, flags=0x%x)", offset, length, flags);

    if (handle == NULL || length == 0) {
        return OS_EINVALPARAMS;
    }

    oserr = SHMResolve(handle->ID, &source);
    if (oserr != OS_EOK) {
        return oserr;
    }

    if (source.View != NULL) {
        oserr = SHMViewMap(source.GlobalHandleID, source.View, handle, offset, length, flags);
        goto exit;
    }

    shmBuffer = source.Buffer;

    // SHM_PRIVATE requires the current memory space to be related to
    // shmBuffer->Owner.
    if (shmBuffer->Flags & SHM_PRIVATE) {
        oserr = AreMemorySpacesRelated(shmBuffer->Owner, GetCurrentMemorySpace());
        if (oserr != OS_EOK) {
            oserr = OS_EPERMISSIONS;
            goto exit;
        }
    }

    // The offset picks the first page, for a new mapping and for an update. It
    // must name a byte of the buffer. The unused end of a last page that is not
    // full is not part of the buffer. The clamped length then ends inside the
    // buffer, so every page of the range has a slot in Pages.
    if (offset >= shmBuffer->Length) {
        WARNING("SHMMap: id %u, offset 0x%zx is not below the length 0x%zx",
                shmBuffer->ID, offset, shmBuffer->Length);
        oserr = OS_EINVALPARAMS;
        goto exit;
    }

    // Calculate the actual length of the mapping.
    clampedLength = __ClampLength(shmBuffer, offset, length);
    if (handle->Buffer != NULL) {
        // When the offset matches, update the existing mapping's length or
        // access flags.
        if (handle->Offset == offset) {
            oserr = __UpdateMapping(shmBuffer, handle, clampedLength, flags);
            goto exit;
        }

        // Keep the previous mapping until the new mapping has been created.
    }

    oserr = __CreateMapping(shmBuffer, offset, clampedLength, flags, &mapping);
    if (oserr != OS_EOK) {
        goto exit;
    }
    TRACE("SHMMap: mapping: 0x%p\n", mapping);

    if (handle->Buffer != NULL) {
        oserr = __UnmapBuffer(handle, (vaddr_t)handle->Buffer, handle->Length);
        if (oserr != OS_EOK) {
            cleanupStatus = MemorySpaceUnmap(
                GetCurrentMemorySpace(),
                (vaddr_t)mapping,
                clampedLength
            );
            if (cleanupStatus != OS_EOK) {
                ERROR("SHMMap: rollback MemorySpaceUnmap id %u failed: %u", shmBuffer->ID, cleanupStatus);
            }
            goto exit;
        }
    }

    handle->Buffer = mapping;
    handle->Offset = offset;
    handle->Length = clampedLength;
    oserr = OS_EOK;

exit:
    ReleaseGlobalHandleChecked(source.GlobalHandleID, __func__);
    return oserr;
}

oserr_t
SHMUnmap(
    _InOut_ SHMHandle_t* handle,
    _In_    vaddr_t      address,
    _In_    size_t       length)
{
    oserr_t        oserr;
    SHMReference_t source;
    size_t         offset = address % GetMemorySpacePageSize();

    if (handle == NULL || handle->Buffer == NULL) {
        return OS_EINVALPARAMS;
    }

    oserr = SHMResolve(handle->ID, &source);
    if (oserr != OS_EOK) {
        return oserr;
    }

    if (source.View != NULL) {
        ReleaseGlobalHandleChecked(source.GlobalHandleID, __func__);
        if (length == 0 || length > SIZE_MAX - offset) {
            return OS_EINVALPARAMS;
        }

        oserr = MemorySpaceUnmap(
            GetCurrentMemorySpace(),
            address - offset,
            length + offset
        );
        if (oserr == OS_EOK) {
            handle->Buffer = NULL;
            handle->Offset = 0;
            handle->Length = 0;
        }
        return oserr;
    }
    ReleaseGlobalHandleChecked(source.GlobalHandleID, __func__);

    return __UnmapBuffer(handle, address, length);
}

oserr_t
SHMCommit(
    _In_ uuid_t handle,
    _In_ void*  memoryBase,
    _In_ void*  memory,
    _In_ size_t length)
{
    SHMReference_t    source;
    struct SHMBuffer* shmBuffer;
    oserr_t           oserr;
    size_t            pageSize    = GetMemorySpacePageSize();
    uintptr_t         baseAddress = (uintptr_t)memoryBase;
    uintptr_t         address     = (uintptr_t)memory;
    size_t            clampedLength = 0;
    size_t            index;

    TRACE("SHMCommit(memoryBase=%p, memory=%p, length=0x%zx)",
          memoryBase, memory, length);

    oserr = SHMResolve(handle, &source);
    if (oserr != OS_EOK) {
        return oserr;
    }

    if (source.View != NULL) {
        oserr = SHMViewCommit(source.View, address, length);
        goto exit;
    }
    shmBuffer = source.Buffer;

    // Align the address to a page boundary.
    address &= ~(pageSize - 1);

    // The base address comes from the caller's handle, so the index can be
    // anything. It must name a page of the buffer. An address below the base
    // wraps around in the subtraction.
    index = (address - baseAddress) / pageSize;
    if (address >= baseAddress && index < (size_t)shmBuffer->PageCount &&
        index * pageSize < shmBuffer->Length) {
        clampedLength = __ClampLength(shmBuffer, index * pageSize, length);
    }

    // Nothing is left of a range that starts outside of the buffer.
    if (clampedLength == 0) {
        WARNING("SHMCommit: id %u has no pages for %p, 0x%zx bytes, mapped at %p",
                shmBuffer->ID, memory, length, memoryBase);
        oserr = OS_EINVALPARAMS;
        goto exit;
    }

    // Allocate any missing physical pages in the requested range. The last page
    // of the buffer can be a partial one, so round up. Without a physical page
    // the commit below would map physical address zero.
    oserr = SHMEnsurePhysicalPages(shmBuffer, (int)index, (int)DIVUP(clampedLength, pageSize));
    if (oserr != OS_EOK) {
        ERROR("SHMCommit failed to allocate pages: %u", oserr);
        goto exit;
    }

    // IPC kernel mappings are committed at creation and are never imported.
    // This call only commits the mapping in the current memory space.
    oserr = MemorySpaceCommit(
        GetCurrentMemorySpace(),
        address,
        &shmBuffer->Pages[index],
        clampedLength,
        __MASK,
        MAPPING_PHYSICAL_FIXED
    );
    if (oserr != OS_EOK) {
        ERROR("SHMCommit failed to commit mapping: %u", oserr);
    }

exit:
    ReleaseGlobalHandleChecked(source.GlobalHandleID, __func__);
    return oserr;
}

#define SG_IS_SAME_REGION(memory_region, idx, idx2, pageSize) \
    (((memory_region)->Pages[idx] + (pageSize) == (memory_region)->Pages[idx2]) || \
     ((memory_region)->Pages[idx] == 0 && (memory_region)->Pages[idx2] == 0))

static void
__BuildSG(
    _In_      struct SHMBuffer* shmBuffer,
    _InOut_   int*              sgCountOut,
    _Out_Opt_ SHMSG_t*          sgOut)
{
    size_t pageSize = GetMemorySpacePageSize();

    // With sgOut == NULL, count the scatter-gather entries without filling a list.
    if (!sgOut) {
        int sgCount = 0;
        for (int i = 0; i < shmBuffer->PageCount; i++) {
            if (i == 0 || !SG_IS_SAME_REGION(shmBuffer, i - 1, i, pageSize)) {
                sgCount++;
            }
        }
        *sgCountOut = sgCount;
    }

    // The caller must supply the list capacity in *sgCountOut.
    if (sgOut) {
        int sgCount = *sgCountOut;
        for (int i = 0, j = 0; (i < sgCount) && (j < shmBuffer->PageCount); i++) {
            SHMSG_t* sg = &sgOut[i];

            sg->Address = shmBuffer->Pages[j++];
            sg->Length  = pageSize;

            while ((j < shmBuffer->PageCount) && SG_IS_SAME_REGION(shmBuffer, j - 1, j, pageSize)) {
                sg->Length += pageSize;
                j++;
            }
        }

        // Adjust the first scatter-gather entry for shmBuffer->Offset.
        sgOut[0].Address += shmBuffer->Offset;
        sgOut[0].Length  -= shmBuffer->Offset;
    }
}

static void
__BuildViewSG(
    _In_      const SHMReference_t* source,
    _InOut_   int*                  count,
    _Out_Opt_ SHMSG_t*              entries)
{
    size_t  pageSize  = GetMemorySpacePageSize();
    size_t  position  = source->Buffer->Offset + source->Offset;
    size_t  remaining = source->Length;
    size_t  pageOffset;
    size_t  bytes;
    paddr_t address;
    SHMSG_t segment   = { 0 };
    int     capacity  = entries != NULL ? *count : 0;
    int     used      = 0;
    bool    contiguous;

    while (remaining != 0) {
        pageOffset = position % pageSize;
        bytes = MIN(remaining, pageSize - pageOffset);
        address = source->Buffer->Pages[position / pageSize];

        if (address != 0) {
            address += pageOffset;
        }

        contiguous = segment.Length != 0 &&
            ((segment.Address == 0 && address == 0) ||
             (segment.Address != 0 && address == segment.Address + segment.Length));
        if (!contiguous) {
            if (segment.Length != 0) {
                if (entries != NULL && used < capacity) {
                    entries[used] = segment;
                }
                used++;
            }

            segment.Address = address;
            segment.Length = 0;
        }

        segment.Length += bytes;
        position += bytes;
        remaining -= bytes;
    }

    if (entries != NULL && used < capacity) {
        entries[used] = segment;
    }

    used++;

    // Update the count with the number of scatter-gather entries used.
    *count = entries == NULL ? used : MIN(used, capacity);
}

oserr_t
SHMBuildSG(
    _In_      uuid_t   handle,
    _InOut_   int*     sgCountOut,
    _Out_Opt_ SHMSG_t* sgOut)
{
    SHMReference_t source;
    oserr_t        status;

    if (sgCountOut == NULL || (sgOut != NULL && *sgCountOut <= 0)) {
        return OS_EINVALPARAMS;
    }

    status = SHMResolve(handle, &source);
    if (status != OS_EOK) {
        return status;
    }

    MutexLock(&source.Buffer->Mutex);
    if (source.View != NULL) {
        __BuildViewSG(&source, sgCountOut, sgOut);
    } else {
        __BuildSG(source.Buffer, sgCountOut, sgOut);
    }
    MutexUnlock(&source.Buffer->Mutex);

    ReleaseGlobalHandleChecked(source.GlobalHandleID, __func__);
    return OS_EOK;
}
