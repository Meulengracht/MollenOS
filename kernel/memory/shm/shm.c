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
 * Core shared-memory buffer creation, backing page allocation, and teardown.
 */

//#define __TRACE

#include <arch/cache.h>
#include <debug.h>
#include <ds/streambuffer.h>
#include <handles/handle.h>
#include <handles/paths.h>
#include <heap.h>
#include <limits.h>
#include <machine.h>
#include <os/barrier.h>
#include <shm/shm.h>
#include <string.h>

#include "private.h"

/**
 * @brief Clean and invalidate the CPU data cache for every page of a buffer.
 *
 * Dirty lines are written to RAM and then every line of the pages is dropped.
 * Pages that are next to each other in physical memory are handled with one
 * call. Entries that are zero (pages never allocated) are skipped.
 */
static void
__CleanInvalidatePages(
    _In_ struct SHMBuffer* buffer)
{
    size_t  pageSize = GetMemorySpacePageSize();
    paddr_t runStart;
    size_t  runLength;
    int     i = 0;

    while (i < buffer->PageCount) {
        if (buffer->Pages[i] == 0) {
            i++;
            continue;
        }

        runStart = buffer->Pages[i];
        runLength = pageSize;
        i++;
        while (i < buffer->PageCount && buffer->Pages[i] == runStart + runLength) {
            runLength += pageSize;
            i++;
        }
        ArchDataCacheCleanInvalidate(runStart, runLength);
    }
}

static oserr_t
__UnmapPageMapping(
    _In_ struct SHMBuffer* buffer)
{
    oserr_t status;

    if (buffer->PageMapping == 0) {
        return OS_EOK;
    }

    status = MemorySpaceUnmap(
        GetCurrentMemorySpace(),
        buffer->PageMapping,
        GetMemorySpacePageSize()
    );
    if (status == OS_EOK) {
        buffer->PageMapping = 0;
    }
    return status;
}

static void
__SHMBufferDelete(
    _In_ void* resource)
{
    struct SHMBuffer* shmBuffer = resource;
    oserr_t           oserr;

    if (shmBuffer == NULL) {
        return;
    }

    // The kernel mapping is missing when the creation of the buffer failed.
    if (SHM_KIND(shmBuffer->Flags) == SHM_IPC && shmBuffer->KernelMapping != 0) {
        SHMIPCWakeSenders(shmBuffer);
    }

    oserr = __UnmapPageMapping(shmBuffer);
    if (oserr != OS_EOK) {
        ERROR("__SHMBufferDelete: page unmap id %u failed: %u", shmBuffer->ID, oserr);
        return;
    }

    if (shmBuffer->KernelMapping != 0) {
        oserr = MemorySpaceUnmap(
            GetCurrentMemorySpace(),
            shmBuffer->KernelMapping,
            shmBuffer->Length
        );
        if (oserr != OS_EOK) {
            ERROR("__SHMBufferDelete: kernel unmap id %u failed: %u", shmBuffer->ID, oserr);
            // The handle destructor cannot report failure. Keep the buffer and
            // its backing allocated while the kernel mapping still exists.
            return;
        }
        shmBuffer->KernelMapping = 0;
    }

    // Reserved backing returns to the memory component recorded at allocation.
    if (shmBuffer->Allocation.Owner != NULL) {
        oserr = SystemMemoryReleaseAllocation(&shmBuffer->Allocation);
        if (oserr != OS_EOK) {
            ERROR("__SHMBufferDelete: SystemMemoryReleaseAllocation id %u failed: %u", shmBuffer->ID, oserr);
        }
    } else {
        // Uncached storage: the last reference to the buffer is gone. Drop the
        // cache lines of its pages before they go back to the allocator, so
        // the next user of the pages finds no line left by this buffer.
        if (shmBuffer->CpuCache == SHMCpuCacheUncached) {
            __CleanInvalidatePages(shmBuffer);
        }
        FreePhysicalMemory(shmBuffer->PageCount, &shmBuffer->Pages[0]);
    }

    if (shmBuffer->Regions != NULL) {
        kfree(shmBuffer->Regions);
    }
    MutexDestruct(&shmBuffer->Mutex);
    kfree(shmBuffer);
}

static struct SHMBuffer*
__SHMBufferNew(
    _In_ size_t       offset,
    _In_ size_t       size,
    _In_ unsigned int flags)
{
    struct SHMBuffer* buffer;
    size_t            pageSize   = GetMemorySpacePageSize();
    size_t            pageCount  = DIVUP(offset + size, pageSize);
    size_t            structSize = sizeof(struct SHMBuffer) + (pageCount * sizeof(uintptr_t));

    buffer = kmalloc(structSize);
    if (buffer == NULL) {
        return NULL;
    }
    memset(buffer, 0, structSize);

    MutexConstruct(&buffer->Mutex, MUTEX_FLAG_PLAIN);
    buffer->ID = CreateHandle(
        HandleTypeSHM,
        NULL,
        __SHMBufferDelete,
        buffer
    );
    if (buffer->ID == UUID_INVALID) {
        MutexDestruct(&buffer->Mutex);
        kfree(buffer);
        return NULL;
    }

    buffer->Owner = GetCurrentMemorySpace();
    buffer->PageCount = (int)pageCount;
    buffer->Offset = offset;
    buffer->Length = size;
    buffer->Flags = flags;

    return buffer;
}

static unsigned int
__MapFlagsForIPC(
    _In_ SHM_t* shm)
{
    unsigned int flags = MAPPING_USERSPACE | MAPPING_PERSISTENT | MAPPING_COMMIT;
    if (shm->Flags & MAPPING_CLEAN) {
        flags |= MAPPING_CLEAN;
    }
    return flags;
}

// Maps the buffer for both the creating process and the kernel. IPC buffers
// and asynchronous completion rings use this. The kernel mapping lets the kernel
// write into the buffer from any address space, also from interrupt handlers.
// On failure the caller unmaps *userMappingOut if it was set, and the buffer
// destructor removes a kernel mapping that was already recorded.
static oserr_t
__CreateKernelSharedBuffer(
    _In_  struct SHMBuffer* buffer,
    _In_  SHM_t*            shm,
    _Out_ void**            userMappingOut)
{
    MemorySpace_t* memorySpace    = GetCurrentMemorySpace();
    unsigned int   userMapFlags   = __MapFlagsForIPC(shm);
    unsigned int   kernelMapFlags = MAPPING_COMMIT | MAPPING_PERSISTENT;
    oserr_t        oserr;
    vaddr_t        userMapping;
    vaddr_t        kernelMapping;

    TRACE("__CreateKernelSharedBuffer(id=%u, size=%zu)", buffer->ID, shm->Size);

    oserr = MemorySpaceMap(
        memorySpace,
        &(struct MemorySpaceMapOptions) {
            .SHMTag = buffer->ID,
            .Pages = &buffer->Pages[0],
            .Length = shm->Size,
            .Mask = __MASK,
            .Flags = userMapFlags,
            .PlacementFlags = MAPPING_VIRTUAL_PROCESS
        },
        &userMapping
    );
    if (oserr != OS_EOK) {
        ERROR("__CreateKernelSharedBuffer: MemorySpaceMap user mapping id %u, size %zu failed: %u",
              buffer->ID, shm->Size, oserr);
        return oserr;
    }

    *userMappingOut = (void*)userMapping;

    oserr = MemorySpaceMap(
        memorySpace,
        &(struct MemorySpaceMapOptions) {
            .SHMTag = buffer->ID,
            .Pages = &buffer->Pages[0],
            .Length = shm->Size,
            .Mask = __MASK,
            .Flags = kernelMapFlags,
            .PlacementFlags = MAPPING_PHYSICAL_FIXED | MAPPING_VIRTUAL_GLOBAL
        },
        &kernelMapping
    );
    if (oserr != OS_EOK) {
        ERROR("__CreateKernelSharedBuffer: MemorySpaceMap kernel mapping id %u, size %zu failed: %u",
              buffer->ID, shm->Size, oserr);
        return oserr;
    }

    buffer->KernelMapping = kernelMapping;
    return OS_EOK;
}

static oserr_t
__CreateIPCBuffer(
    _In_  struct SHMBuffer* buffer,
    _In_  SHM_t*            shm,
    _Out_ void**            userMappingOut)
{
    oserr_t oserr;

    // IPC buffers need userspace and kernel mappings. The kernel mapping lets
    // another process send messages without mapping the buffer into its own
    // address space.
    oserr = __CreateKernelSharedBuffer(buffer, shm, userMappingOut);
    if (oserr != OS_EOK) {
        return oserr;
    }

    SHMIPCInitialize(buffer, shm->Size);
    return OS_EOK;
}

static unsigned int
__MapFlagsForTrap(
    _In_ SHM_t* shm)
{
    unsigned int flags = MAPPING_USERSPACE | MAPPING_PERSISTENT | MAPPING_TRAPPAGE;
    if (shm->Flags & MAPPING_CLEAN) {
        flags |= MAPPING_CLEAN;
    }
    return flags;
}

static oserr_t
__CreateTrapBuffer(
    _In_  struct SHMBuffer* buffer,
    _In_  SHM_t*            shm,
    _Out_ void**            userMappingOut)
{
    unsigned int mapFlags = __MapFlagsForTrap(shm);
    oserr_t      oserr;
    vaddr_t      mapping;

    // Reserve the range without physical pages. Access to an unmapped page
    // triggers a signal.
    oserr = MemorySpaceMap(
        GetCurrentMemorySpace(),
        &(struct MemorySpaceMapOptions) {
            .SHMTag = buffer->ID,
            .Length = shm->Size,
            .Flags = mapFlags,
            .PlacementFlags = MAPPING_VIRTUAL_PROCESS
        },
        &mapping
    );
    if (oserr != OS_EOK) {
        return oserr;
    }
    *userMappingOut = (void*)mapping;
    return OS_EOK;
}

static unsigned int
__MapFlagsForRegular(
    _In_ SHM_t* shm)
{
    unsigned int flags = MAPPING_PERSISTENT | MAPPING_USERSPACE;
    if (shm->Flags & SHM_CLEAN) {
        flags |= MAPPING_CLEAN;
    }
    if (shm->Flags & SHM_COMMIT) {
        flags |= MAPPING_COMMIT;
    }
    if (!(shm->Access & SHM_ACCESS_WRITE)) {
        flags |= MAPPING_READONLY;
    }
    if (shm->Access & SHM_ACCESS_EXECUTE) {
        flags |= MAPPING_EXECUTABLE;
    }
    return flags;
}

static oserr_t
__CreateRegularMappedBuffer(
    _In_  struct SHMBuffer* buffer,
    _In_  SHM_t*            shm,
    _Out_ void**            userMappingOut)
{
    unsigned int mapFlags = __MapFlagsForRegular(shm);
    oserr_t      oserr;
    vaddr_t      mapping;

    oserr = MemorySpaceMap(
        GetCurrentMemorySpace(),
        &(struct MemorySpaceMapOptions) {
            .SHMTag = buffer->ID,
            .Pages = &buffer->Pages[0],
            .Length = shm->Size,
            .Mask = __MASK,
            .Flags = mapFlags,
            .PlacementFlags = MAPPING_VIRTUAL_PROCESS
        },
        &mapping
    );
    if (oserr != OS_EOK) {
        return oserr;
    }
    *userMappingOut = (void*)mapping;
    return OS_EOK;
}

static oserr_t
__CreateRegularUnmappedBuffer(
    _In_  struct SHMBuffer* buffer,
    _In_  SHM_t*            shm,
    _Out_ void**            userMappingOut)
{
    unsigned int mapFlags = __MapFlagsForRegular(shm);
    oserr_t      oserr;
    vaddr_t      mapping;

    // Reserve the virtual range without committing physical pages.
    oserr = MemorySpaceMap(
        GetCurrentMemorySpace(),
        &(struct MemorySpaceMapOptions) {
            .SHMTag = buffer->ID,
            .Length = shm->Size,
            .Mask = __MASK,
            .Flags = mapFlags,
            .PlacementFlags = MAPPING_VIRTUAL_PROCESS
        },
        &mapping
    );
    if (oserr != OS_EOK) {
        return oserr;
    }
    *userMappingOut = (void*)mapping;
    return OS_EOK;
}

static oserr_t
__CreateRegularBuffer(
    _In_  struct SHMBuffer* buffer,
    _In_  SHM_t*            shm,
    _Out_ void**            userMappingOut)
{
    if (shm->Flags & SHM_COMMIT) {
        return __CreateRegularMappedBuffer(buffer, shm, userMappingOut);
    }
    return __CreateRegularUnmappedBuffer(buffer, shm, userMappingOut);
}

void
SHMConstructHandle(
    _Out_    SHMHandle_t* handle,
    _In_     uuid_t       shmID,
    _In_     size_t       capacity,
    _In_     size_t       length,
    _In_     size_t       offset,
    _In_Opt_ void*        mapping)
{
    // Set up the initial SHM handle.
    handle->ID = shmID;
    handle->Capacity = capacity;
    handle->Length = length;
    handle->Offset = offset;
    handle->Buffer = mapping;
}

oserr_t
SHMCreate(
    _In_  SHM_t*       shm,
    _Out_ SHMHandle_t* handle)
{
    struct SHMBuffer* buffer;
    oserr_t           oserr;
    oserr_t           cleanupStatus;
    void*             mapping = NULL;

    TRACE("SHMCreate(shm=%p, handle=%p)", shm, handle);
    if (shm == NULL || handle == NULL || shm->Size == 0) {
        WARNING("SHMCreate: missing request, output or buffer size");
        return OS_EINVALPARAMS;
    }

    // Only regular, trap, IPC and asynchronous ring storage can be created
    // through this API. Any other kind value must not fall through to ordinary
    // allocation.
    if (SHM_KIND(shm->Flags) != 0 && SHM_KIND(shm->Flags) != SHM_TRAP &&
        SHM_KIND(shm->Flags) != SHM_IPC && SHM_KIND(shm->Flags) != SHM_ASYNC) {
        return OS_ENOTSUPPORTED;
    }

    // Region layouts require ordinary SHM with pages committed at creation.
    if (shm->Flags & SHM_REGIONS) {
        if (SHM_KIND(shm->Flags) != 0 || !(shm->Flags & SHM_COMMIT)) {
            return OS_EINVALPARAMS;
        }
    }

    // An IPC buffer needs room for the stream header and at least one data
    // byte. Reject smaller buffers before creating a handle or mapping storage.
    if (SHM_KIND(shm->Flags) == SHM_IPC && shm->Size <= sizeof(streambuffer_t)) {
        WARNING("SHMCreate: IPC size %zu must exceed stream header size %zu", shm->Size, sizeof(streambuffer_t));
        return OS_EINVALPARAMS;
    }

    buffer = __SHMBufferNew(0, shm->Size, shm->Flags);
    if (buffer == NULL) {
        ERROR("SHMCreate: __SHMBufferNew size %zu, flags 0x%x failed", shm->Size, shm->Flags);
        return OS_EOOM;
    }

    // Select the buffer type from the flags.
    if (SHM_KIND(shm->Flags) == SHM_IPC) {
        oserr = __CreateIPCBuffer(buffer, shm, &mapping);
    } else if (SHM_KIND(shm->Flags) == SHM_ASYNC) {
        // The asynchronous queue writes the ring header when it is created.
        oserr = __CreateKernelSharedBuffer(buffer, shm, &mapping);
    } else if (SHM_KIND(shm->Flags) == SHM_TRAP) {
        oserr = __CreateTrapBuffer(buffer, shm, &mapping);
    } else {
        oserr = __CreateRegularBuffer(buffer, shm, &mapping);
    }

    if (oserr != OS_EOK) {
        ERROR("SHMCreate: buffer setup id %u, kind 0x%x failed: %u", buffer->ID, SHM_KIND(shm->Flags), oserr);
        goto error;
    }

    // Register the buffer under the requested key.
    if (shm->Key != NULL) {
        oserr = RegisterHandlePath(buffer->ID, shm->Key);
        if (oserr != OS_EOK) {
            ERROR("SHMCreate: RegisterHandlePath id %u failed: %u", buffer->ID, oserr);
            goto error;
        }
    }

    SHMConstructHandle(
        handle,
        buffer->ID,
        shm->Size,
        shm->Size,
        0,
        mapping
    );
    TRACE("SHMCreate: published id %u, size %zu", buffer->ID, shm->Size);
    return OS_EOK;

error:
    if (mapping != NULL) {
        cleanupStatus = MemorySpaceUnmap(GetCurrentMemorySpace(), (vaddr_t)mapping, shm->Size);
        if (cleanupStatus != OS_EOK) {
            ERROR("SHMCreate: user unmap id %u failed during rollback: %u", buffer->ID, cleanupStatus);
            // Keep the creator's reference while its pages remain mapped. Group
            // teardown removes the address spaces before releasing their grants.
            return oserr;
        }
    }

    // The registered handle schedules kernel-mapping and backing cleanup once
    // its final reference ends, including any concurrent IPC send references.
    cleanupStatus = DestroyHandle(buffer->ID);
    if (cleanupStatus != OS_EOK && cleanupStatus != OS_EINCOMPLETE) {
        ERROR("SHMCreate: DestroyHandle id %u failed during rollback: %u", buffer->ID, cleanupStatus);
    }
    return oserr;
}

oserr_t
SHMCreateDeviceBuffer(
    _In_  size_t       size,
    _In_  size_t       alignment,
    _In_  size_t       boundary,
    _Out_ SHMHandle_t* handle)
{
    struct SystemMemoryAllocation allocation = { 0 };
    struct SHMBuffer*             buffer;
    size_t                        pageSize = GetMemorySpacePageSize();
    unsigned int                  flags = MAPPING_USERSPACE | MAPPING_PERSISTENT | MAPPING_COMMIT | MAPPING_CLEAN;
    vaddr_t                       mapping;
    oserr_t                       oserr;
    oserr_t                       cleanupStatus;

    if (handle == NULL || size == 0 || size % pageSize != 0) {
        return OS_EINVALPARAMS;
    }

    oserr = SystemMemoryAllocateDevice(
        &GetMachine()->PhysicalMemory,
        size,
        alignment,
        boundary,
        &allocation
    );
    if (oserr != OS_EOK) {
        return oserr;
    }

    buffer = __SHMBufferNew(0, size, SHM_COMMIT | SHM_CLEAN);
    if (buffer == NULL) {
        cleanupStatus = SystemMemoryReleaseAllocation(&allocation);
        if (cleanupStatus != OS_EOK) {
            ERROR("SHMCreateDeviceBuffer: SystemMemoryReleaseAllocation failed during rollback: %u", cleanupStatus);
        }
        return OS_EOOM;
    }

    // Store the allocation in the buffer before creating any mappings.
    // The buffer destructor releases the allocation.
    buffer->Allocation = allocation;
    memset(&allocation, 0, sizeof(allocation));
    for (int i = 0; i < buffer->PageCount; i++) {
        buffer->Pages[i] = buffer->Allocation.PhysicalBase + ((paddr_t)i * pageSize);
    }

    // MAPPING_CLEAN zeroes the pages before they are mapped, so a device never
    // sees data an earlier user left behind. With MAPPING_NOCACHE the zeroes are
    // in RAM then, and no cache holds a line of the pages.
    if (SHMBufferUncached(buffer)) {
        flags |= MAPPING_NOCACHE;
    }
    oserr = MemorySpaceMap(
        GetCurrentMemorySpace(),
        &(struct MemorySpaceMapOptions) {
            .SHMTag = buffer->ID,
            .Pages = &buffer->Pages[0],
            .Length = size,
            .Mask = __MASK,
            .Flags = flags,
            .PlacementFlags = MAPPING_PHYSICAL_FIXED | MAPPING_VIRTUAL_PROCESS
        },
        &mapping
    );
    if (oserr != OS_EOK) {
        cleanupStatus = DestroyHandle(buffer->ID);
        if (cleanupStatus != OS_EOK && cleanupStatus != OS_EINCOMPLETE) {
            ERROR("SHMCreateDeviceBuffer: DestroyHandle id %u failed during rollback: %u", buffer->ID, cleanupStatus);
        }
        return oserr;
    }

    SHMConstructHandle(handle, buffer->ID, size, size, 0, (void*)mapping);
    return OS_EOK;
}

oserr_t
SHMCreateStorage(
    _In_  size_t                 size,
    _In_  enum SHMCpuCachePolicy cpuCache,
    _Out_ SHMHandle_t*           handle)
{
    struct SHMBuffer* buffer;
    size_t            pageSize = GetMemorySpacePageSize();
    unsigned int      flags = MAPPING_USERSPACE | MAPPING_PERSISTENT | MAPPING_COMMIT | MAPPING_CLEAN;
    vaddr_t           mapping;
    oserr_t           oserr;
    oserr_t           cleanupStatus;

    if (handle == NULL || size == 0) {
        WARNING("SHMCreateStorage: missing output or buffer size");
        return OS_EINVALPARAMS;
    }

    // The page count is kept as an int, and rounding up to whole pages must
    // not wrap around.
    if (size > SIZE_MAX - (pageSize - 1) || DIVUP(size, pageSize) > (size_t)INT_MAX) {
        WARNING("SHMCreateStorage: size %zu is too large", size);
        return OS_EINVALPARAMS;
    }

    if (cpuCache != SHMCpuCacheCached && cpuCache != SHMCpuCacheUncached) {
        WARNING("SHMCreateStorage: unknown CPU cache policy %u", (unsigned int)cpuCache);
        return OS_EINVALPARAMS;
    }

    // The same flags as SHMCreate with SHM_COMMIT | SHM_CLEAN and read and
    // write access. Without SHM_PRIVATE grant tokens can share the buffer.
    buffer = __SHMBufferNew(0, size, SHM_COMMIT | SHM_CLEAN);
    if (buffer == NULL) {
        ERROR("SHMCreateStorage: __SHMBufferNew size %zu failed", size);
        return OS_EOOM;
    }

    // Set the policy before the buffer gets pages. The buffer destructor frees
    // the pages, and for uncached storage it cleans and invalidates them first.
    // So every failure path below only has to destroy the handle.
    buffer->CpuCache = cpuCache;

    // On failure the allocator leaves no page in the array.
    oserr = AllocatePhysicalMemory(__MASK, buffer->PageCount, &buffer->Pages[0]);
    if (oserr != OS_EOK) {
        ERROR("SHMCreateStorage: AllocatePhysicalMemory id %u, %i pages failed: %u",
              buffer->ID, buffer->PageCount, oserr);
        goto error;
    }

    // Hand the pages over before the first uncached access. An earlier user
    // may have left dirty lines for them. Evicting such a line later would
    // write its old bytes over this buffer. Clean and invalidate writes them
    // to RAM now and drops every line, so the zeroing below is final.
    if (cpuCache == SHMCpuCacheUncached) {
        __CleanInvalidatePages(buffer);
        flags |= MAPPING_NOCACHE;
    }

    // MAPPING_CLEAN zeroes the pages before they are mapped. For uncached
    // storage the zeroes are in RAM and no cache holds a line of the pages when
    // the mapping appears.
    oserr = MemorySpaceMap(
        GetCurrentMemorySpace(),
        &(struct MemorySpaceMapOptions) {
            .SHMTag = buffer->ID,
            .Pages = &buffer->Pages[0],
            .Length = size,
            .Mask = __MASK,
            .Flags = flags,
            .PlacementFlags = MAPPING_PHYSICAL_FIXED | MAPPING_VIRTUAL_PROCESS
        },
        &mapping
    );
    if (oserr != OS_EOK) {
        ERROR("SHMCreateStorage: MemorySpaceMap id %u, size %zu failed: %u", buffer->ID, size, oserr);
        goto error;
    }

    TRACE("SHMCreateStorage: published id %u, size %zu, policy %u", buffer->ID, size, (unsigned int)cpuCache);
    SHMConstructHandle(handle, buffer->ID, size, size, 0, (void*)mapping);
    return OS_EOK;

error:
    // Nothing else holds the buffer yet, so this drops the last reference and
    // the destructor releases the pages.
    cleanupStatus = DestroyHandle(buffer->ID);
    if (cleanupStatus != OS_EOK && cleanupStatus != OS_EINCOMPLETE) {
        ERROR("SHMCreateStorage: DestroyHandle id %u failed during rollback: %u", buffer->ID, cleanupStatus);
    }
    return oserr;
}

static oserr_t
__AllocateSHMPage(
    _In_  struct SHMBuffer* buffer,
    _Out_ paddr_t*          pageOut)
{
    paddr_t page;
    vaddr_t mapping;
    oserr_t status;

    // The page would be zeroed through a cached kernel mapping below. That
    // leaves dirty cache lines, and evicting them later overwrites what the
    // uncached views wrote. Uncached buffers get all their pages at creation,
    // so a missing page means something went wrong.
    if (SHMBufferUncached(buffer)) {
        ERROR("__AllocateSHMPage: id %u is uncached and cannot get pages after creation", buffer->ID);
        return OS_ENOTSUPPORTED;
    }

    status = AllocatePhysicalMemory(__MASK, 1, &page);
    if (status != OS_EOK) {
        return status;
    }

    if (buffer->Flags & SHM_CLEAN) {
        // Zero through a writable kernel mapping before any view can use the page.
        status = MemorySpaceMap(
            GetCurrentMemorySpace(),
            &(struct MemorySpaceMapOptions) {
                .Pages = &page,
                .Length = GetMemorySpacePageSize(),
                .Mask = __MASK,
                .Flags = MAPPING_COMMIT | MAPPING_PERSISTENT | MAPPING_CLEAN,
                .PlacementFlags = MAPPING_PHYSICAL_FIXED | MAPPING_VIRTUAL_GLOBAL
            },
            &mapping
        );
        if (status != OS_EOK) {
            FreePhysicalMemory(1, &page);
            return status;
        }
        buffer->PageMapping = mapping;
    }

    // Views may read the page array without the buffer mutex. Make the zeroes
    // visible before publishing the physical address.
    smp_wmb();
    // If unmap fails, the initialized page and its mapping must stay together.
    *pageOut = page;
    return __UnmapPageMapping(buffer);
}

oserr_t
SHMEnsurePhysicalPages(
    _In_ struct SHMBuffer* shmBuffer,
    _In_ int               pageStart,
    _In_ int               pageCount)
{
    oserr_t oserr;

    MutexLock(&shmBuffer->Mutex);
    oserr = __UnmapPageMapping(shmBuffer);
    if (oserr != OS_EOK) {
        goto exit;
    }

    for (int i = 0; i < pageCount; i++) {
        if (shmBuffer->Pages[pageStart + i]) {
            continue;
        }

        oserr = __AllocateSHMPage(
            shmBuffer,
            &shmBuffer->Pages[pageStart + i]
        );
        if (oserr != OS_EOK) {
            goto exit;
        }

        TRACE("SHMEnsurePhysicalPages: allocated page %i=0x%llx",
              i, (unsigned long long)shmBuffer->Pages[pageStart + i]);
    }
exit:
    MutexUnlock(&shmBuffer->Mutex);
    return oserr;
}
