/**
 * MollenOS
 *
 * Copyright 2018, Philip Meulengracht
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
 *
 * Memory Space Interface
 * - Implementation of virtual memory address spaces. This underlying
 *   hardware must support the __OSCONFIG_HAS_MMIO define to use this.
 */

#define __MODULE "MEM2"

//#define __TRACE

#include <arch/mmu.h>
#include <arch/utils.h>
#include <debug.h>
#include <heap.h>
#include <machine.h>
#include <memoryspace.h>
#include <string.h>
#include <threading.h>
#include "private.h"

#define __PMTYPE(_flags) ((_flags) & MAPPING_PHYSICAL_MASK)
#define __VMTYPE(_flags) ((_flags) & MAPPING_VIRTUAL_MASK)

static oserr_t
__VerifyFixedVirtualAddress(
    _In_  struct MemorySpaceMapOptions* options,
    _Out_ vaddr_t*                      baseAddressOut)
{
    if (options->VirtualStart == 0) {
        ERROR("__AllocateVirtualMemory: MAPPING_VIRTUAL_FIXED was set, but options->VirtualStart not provided");
        return OS_EINVALPARAMS;
    }

    // Fixed stack regions must cover at least two pages, including the guard page.
    if ((options->Flags & MAPPING_STACK) && options->Length <= GetMemorySpacePageSize()) {
        return OS_EINVALPARAMS;
    }

    // Align the provided value on a page-boundary
    *baseAddressOut = options->VirtualStart & ~(GetMemorySpacePageSize() - 1);

    // Skip the guard page when returning a stack base.
    if (options->Flags & MAPPING_STACK) {
        *baseAddressOut += GetMemorySpacePageSize();
    }
    return OS_EOK;
}

static oserr_t
__AllocateVirtualMemory(
    _In_  MemorySpace_t*                memorySpace,
    _In_  struct MemorySpaceMapOptions* options,
    _Out_ vaddr_t*                      baseAddressOut)
{
    vaddr_t virtualBase;
    size_t  length = options->Length;

    // Reserve an extra virtual page at the start of a stack.
    // This guard page stays unmapped.
    if (options->Flags & MAPPING_STACK) {
        length += GetMemorySpacePageSize();
    }

    switch (__VMTYPE(options->PlacementFlags)) {
        case MAPPING_VIRTUAL_FIXED: {
            return __VerifyFixedVirtualAddress(options, baseAddressOut);
        } break;

        case MAPPING_VIRTUAL_PROCESS: {
            if (!(memorySpace->Flags & MEMORY_SPACE_APPLICATION)) {
                ERROR("__AllocateVirtualMemory cannot allocate process memory for non-userspace memory space");
                return OS_ENOTSUPPORTED;
            }
            virtualBase = MSMappingAllocate(memorySpace, options, length);
        } break;

        case MAPPING_VIRTUAL_THREAD: {
            if (!(memorySpace->Flags & MEMORY_SPACE_APPLICATION)) {
                ERROR("__AllocateVirtualMemory cannot allocate TLS memory for non-userspace memory space");
                return OS_ENOTSUPPORTED;
            }
            virtualBase = DynamicMemoryPoolAllocate(&memorySpace->ThreadMemory, length);
        } break;

        case MAPPING_VIRTUAL_GLOBAL: {
            virtualBase = StaticMemoryPoolAllocate(&GetMachine()->GlobalAccessMemory, length);
        } break;

        default: {
            ERROR("__AllocateVirtualMemory: cannot allocate virtual memory for flags: 0x%x", options->PlacementFlags);
            return OS_EINVALPARAMS;
        } break;
    }

    if (virtualBase == 0) {
        ERROR("__AllocateVirtualMemory: cannot allocate size 0x%" PRIxIN, length);
        return OS_EOOM;
    }

    // Skip the guard page for stack mappings.
    if (options->Flags & MAPPING_STACK) {
        virtualBase += GetMemorySpacePageSize();
    }

    *baseAddressOut = virtualBase;
    return OS_EOK;
}

static void
__FreeVirtualMemory(
    _In_ MemorySpace_t* memorySpace,
    _In_ vaddr_t        address,
    _In_ size_t         size,
    _In_ unsigned int   memoryFlags,
    _In_ unsigned int   placementFlags)
{
    // Include the guard page when freeing a stack's virtual region.
    if (memoryFlags & MAPPING_STACK) {
        address -= GetMemorySpacePageSize();
        size += GetMemorySpacePageSize();
    }

    _CRT_UNUSED(size);
    switch (__VMTYPE(placementFlags)) {
        case MAPPING_VIRTUAL_PROCESS: {
            struct MSContext* context = __MSContextGet(memorySpace);
            DynamicMemoryPoolFree(&context->Heap, address);
        } break;

        case MAPPING_VIRTUAL_THREAD: {
            DynamicMemoryPoolFree(&memorySpace->ThreadMemory, address);
        } break;

        case MAPPING_VIRTUAL_GLOBAL: {
            StaticMemoryPoolFree(&GetMachine()->GlobalAccessMemory, address);
        } break;

        default:
            break;
    }
}

// Takes back the first pages of a mapping that could not be completed. Other cores can have
// used them already, so they must forget the translations before the memory or the addresses
// are used for something else. The frames are not given back here, but in MSMap.
static void
__RemoveInstalledPages(
    _In_ MemorySpace_t* memorySpace,
    _In_ vaddr_t        address,
    _In_ int            pageCount)
{
    int     pagesFreed;
    int     pagesCleared;
    oserr_t oserr;

    if (pageCount == 0) {
        return;
    }

    oserr = ArchMmuClearVirtualPages(
            memorySpace,
            address,
            pageCount,
            NULL,
            &pagesFreed,
            &pagesCleared
    );
    if (oserr != OS_EOK) {
        ERROR("__RemoveInstalledPages: only %i of %i pages at 0x%" PRIxIN " were removed: %u",
              pagesCleared, pageCount, address, oserr);
    }
    if (pagesCleared != 0) {
        MSSync(memorySpace, address, (size_t)pagesCleared * GetMemorySpacePageSize());
    }
}

static oserr_t
__ReserveMapping(
    _In_ MemorySpace_t* memorySpace,
    _In_ vaddr_t        virtualBase,
    _In_ unsigned int   flags,
    _In_ int            pageCount)
{
    int     pagesReserved;
    oserr_t oserr;
    TRACE("__ReserveMapping(pageCount=%i)", pageCount);

    oserr = ArchMmuReserveVirtualPages(
            memorySpace,
            virtualBase,
            pageCount,
            flags,
            &pagesReserved
    );
    if (oserr != OS_EOK) {
        __RemoveInstalledPages(memorySpace, virtualBase, pagesReserved);
    }
    return oserr;
}

static oserr_t
__CommitMapping(
        _In_ MemorySpace_t* memorySpace,
        _In_ vaddr_t        address,
        _In_ paddr_t*       pages,
        _In_ int            pageCount,
        _In_ unsigned int   flags)
{
    int     pagesUpdated;
    oserr_t oserr;

    // Other threads can use the pages as soon as they are mapped, so they are zeroed before
    // that. It also works for a mapping that is read-only or in another memory space.
    if (flags & MAPPING_CLEAN) {
        for (int i = 0; i < pageCount; i++) {
            oserr = ArchMmuZeroFrame(pages[i], flags);
            if (oserr != OS_EOK) {
                ERROR("__CommitMapping: ArchMmuZeroFrame 0x%" PRIxIN " failed: %u", pages[i], oserr);
                return oserr;
            }
        }
    }

    oserr = ArchMmuSetVirtualPages(
            memorySpace,
            address,
            pages,
            pageCount,
            flags,
            &pagesUpdated
    );
    if (oserr != OS_EOK) {
        __RemoveInstalledPages(memorySpace, address, pagesUpdated);
    }
    return oserr;
}

static oserr_t
__ContiguousMapping(
        _In_ MemorySpace_t* memorySpace,
        _In_ vaddr_t        virtualStart,
        _In_ paddr_t        physicalStart,
        _In_ int            pageCount,
        _In_ unsigned int   flags)
{
    int     pagesUpdated;
    oserr_t oserr;

    oserr = ArchMmuSetContiguousVirtualPages(
            memorySpace,
            virtualStart,
            physicalStart,
            pageCount,
            flags | MAPPING_COMMIT,
            &pagesUpdated
    );
    if (oserr != OS_EOK) {
        __RemoveInstalledPages(memorySpace, virtualStart, pagesUpdated);
    }
    return oserr;
}

static oserr_t
__MapSHMPages(
    _In_ MemorySpace_t* memorySpace,
    _In_ vaddr_t        address,
    _In_ paddr_t*       pages,
    _In_ int            pageCount,
    _In_ unsigned int   flags)
{
    int          first = 0;
    int          end;
    int          updated;
    bool         committed;
    unsigned int attributes;
    oserr_t      status;

    // Missing backing pages remain reservations until SHM commits them.
    // Group adjacent pages by commit state so fully populated buffers use one MMU call.
    while (first < pageCount) {
        committed = pages[first] != 0;
        end = first + 1;
        while (end < pageCount && (pages[end] != 0) == committed) {
            end++;
        }
        attributes = flags & ~MAPPING_COMMIT;
        if (committed) {
            attributes |= MAPPING_COMMIT;
        }
        status = ArchMmuSetVirtualPages(
            memorySpace,
            address + (size_t)first * GetMemorySpacePageSize(),
            &pages[first],
            end - first,
            attributes,
            &updated
        );
        if (status != OS_EOK) {
            return status;
        }
        first = end;
    }
    return OS_EOK;
}

oserr_t
MSMap(
        _In_  MemorySpace_t*                memorySpace,
        _In_  struct MemorySpaceMapOptions* options,
        _Out_ vaddr_t*                      mappingOut)
{
    struct MSAllocation* allocation;
    int                  pageCount;
    vaddr_t              virtualBase;
    oserr_t              oserr;
    oserr_t              cleanupStatus;
    bool                 allowFreedPages;

    if (memorySpace == NULL || options == NULL) {
        return OS_EINVALPARAMS;
    }
    TRACE("MemorySpaceMap(len=%" PRIuIN ", attribs=0x%x, placement=0x%x)",
          length, memoryFlags, placementFlags);

    if (options->SHMView != NULL) {
        if (__VMTYPE(options->PlacementFlags) != MAPPING_VIRTUAL_PROCESS ||
            __PMTYPE(options->PlacementFlags) != MAPPING_PHYSICAL_FIXED) {
            return OS_ENOTSUPPORTED;
        }
        oserr = SHMViewValidateMapping(options->SHMView, options->SHMOffset,
                                      options->Length, options->Flags);
        if (oserr != OS_EOK) {
            return oserr;
        }
        options->Flags |= MAPPING_PERSISTENT;
    }
    if (__VMTYPE(options->PlacementFlags) == MAPPING_VIRTUAL_FIXED) {
        allowFreedPages = false;
        oserr = MSAllocationFindSHM(
            __MSContextGet(memorySpace),
            options->VirtualStart,
            options->Length,
            allowFreedPages,
            &allocation
        );
        if (oserr != OS_EOK) {
            return oserr;
        }
        if (allocation != NULL) {
            return OS_EPERMISSIONS;
        }
    }

    // Calculate the number of pages in the mapping.
    pageCount = DIVUP(options->Length, GetMemorySpacePageSize());

    // Check for an existing allocation at the fixed address.
    if (__VMTYPE(options->PlacementFlags) == MAPPING_VIRTUAL_FIXED) {
        allocation = MSAllocationLookup(__MSContextGet(memorySpace), options->VirtualStart);
        if (allocation) {
            // Use MAPPING_COMMIT to commit part or all of an existing allocation.
            // Protection changes must use MemorySpaceChangeProtection.
            if (options->Flags & MAPPING_COMMIT) {
                virtualBase = allocation->Address;
                goto getPhysicalPages;
            }
            return OS_ENOTSUPPORTED;
        }

        // Fixed stack regions include a guard page. Exclude it from pageCount.
        if (options->Flags & MAPPING_STACK) {
            pageCount--;
        }
    }

    // Allocate virtual memory first so cleanup can release a single mapping
    // without distinguishing supplied pages from pages allocated here.
    oserr = __AllocateVirtualMemory(memorySpace, options, &virtualBase);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // Set mappingOut before mapping pages. virtualBase will not change after this point.
    if (options->Flags & MAPPING_STACK) {
        *mappingOut = (virtualBase + (pageCount * GetMemorySpacePageSize()));
    } else {
        *mappingOut = virtualBase;
    }

    // Use the reservation path when MAPPING_COMMIT is clear.
    if (!(options->Flags & MAPPING_COMMIT)) {
        oserr = __ReserveMapping(memorySpace, virtualBase, options->Flags, pageCount);
        if (oserr != OS_EOK) {
            goto cleanup;
        }
        return oserr;
    }

    // Contiguous physical mappings use a separate MMU call.
    if (__PMTYPE(options->PlacementFlags) == MAPPING_PHYSICAL_CONTIGUOUS) {
        oserr = __ContiguousMapping(
                memorySpace,
                virtualBase,
                options->PhysicalStart,
                pageCount,
                options->Flags
        );
        if (oserr != OS_EOK) {
            goto cleanup;
        }
        return oserr;
    }

    // Allocate physical pages in options->Pages unless MAPPING_PHYSICAL_FIXED is set.
    // TODO: should we support partially filled pages?
getPhysicalPages:
    if (__PMTYPE(options->PlacementFlags) != MAPPING_PHYSICAL_FIXED) {
        oserr = AllocatePhysicalMemory(options->Mask, pageCount, &options->Pages[0]);
        if (oserr != OS_EOK) {
            ERROR("MemorySpaceMap: cannot allocate physical memory for mapping");
            goto cleanup;
        }
    }

    if (options->SHMView != NULL) {
        oserr = __MapSHMPages(memorySpace, virtualBase, options->Pages, pageCount, options->Flags);
    } else {
        oserr = __CommitMapping(memorySpace, virtualBase, options->Pages, pageCount, options->Flags);
    }
    if (oserr != OS_EOK) {
        ERROR("MemorySpaceMap: cannot commit allocated mappings");

        // Give back the frames that were taken above. Every core has forgotten them by now.
        // The list is cleared too, as it can belong to an SHM buffer, which frees all pages
        // in its list when it is deleted.
        if (__PMTYPE(options->PlacementFlags) != MAPPING_PHYSICAL_FIXED) {
            FreePhysicalMemory(pageCount, &options->Pages[0]);
            memset(&options->Pages[0], 0, (size_t)pageCount * sizeof(paddr_t));
        }
        goto cleanup;
    }
    return oserr;

cleanup:
    if (options->SHMView != NULL) {
        cleanupStatus = MSMappingRollback(memorySpace, virtualBase, options->Length);
        if (cleanupStatus != OS_EOK) {
            oserr = cleanupStatus;
        }
        if (mappingOut != NULL) {
            *mappingOut = 0;
        }
        return oserr;
    }
    __FreeVirtualMemory(
            memorySpace,
            virtualBase,
            options->Length,
            options->Flags,
            options->PlacementFlags
    );
    if (mappingOut) {
        *mappingOut = 0;
    }
    return oserr;
}

oserr_t
MemorySpaceMap(
    _In_  MemorySpace_t*                memorySpace,
    _In_  struct MemorySpaceMapOptions* options,
    _Out_ vaddr_t*                      mappingOut)
{
    struct MSContext* context;
    oserr_t           status;

    if (memorySpace == NULL || options == NULL || mappingOut == NULL) {
        return OS_EINVALPARAMS;
    }
    context = (options->Flags & MAPPING_USERSPACE) ? __MSContextGet(memorySpace) : NULL;
    if (context != NULL) {
        MutexLock(&context->UserCopyLock);
    }
    status = MSMap(memorySpace, options, mappingOut);
    if (context != NULL) {
        MutexUnlock(&context->UserCopyLock);
    }
    return status;
}

static oserr_t
__Commit(
        _In_ MemorySpace_t* memorySpace,
        _In_ vaddr_t        address,
        _In_ uintptr_t*     physicalAddressValues,
        _In_ size_t         size,
        _In_ size_t         pageMask,
        _In_ unsigned int   placementFlags)
{
    int     pageCount = DIVUP(size, GetMemorySpacePageSize());
    int     pagesComitted;
    oserr_t oserr;

    if (!memorySpace || !physicalAddressValues) {
        return OS_EINVALPARAMS;
    }

    if (__PMTYPE(placementFlags) != MAPPING_PHYSICAL_FIXED) {
        oserr = AllocatePhysicalMemory(pageMask, pageCount, &physicalAddressValues[0]);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }

    oserr = ArchMmuCommitVirtualPage(
            memorySpace,
            address,
            &physicalAddressValues[0],
            pageCount,
            &pagesComitted
    );
    if (oserr != OS_EOK) {
        if (__PMTYPE(placementFlags) != MAPPING_PHYSICAL_FIXED) {
            FreePhysicalMemory(pageCount, &physicalAddressValues[0]);
        }
    }
    return oserr;
}

oserr_t
MemorySpaceCommit(
    _In_ MemorySpace_t* memorySpace,
    _In_ vaddr_t        address,
    _In_ uintptr_t*     physicalAddressValues,
    _In_ size_t         size,
    _In_ size_t         pageMask,
    _In_ unsigned int   placementFlags)
{
    struct MSContext*    context;
    struct MSAllocation* allocation;
    size_t               pageSize = GetMemorySpacePageSize();
    size_t               count;
    oserr_t              status;
    bool                 allowFreedPages;

    if (memorySpace == NULL || physicalAddressValues == NULL) {
        return OS_EINVALPARAMS;
    }
    context = __MSContextGet(memorySpace);
    if (context != NULL) {
        MutexLock(&context->UserCopyLock);
    }
    allowFreedPages = false;
    status = MSAllocationFindSHM(
        context,
        address,
        size,
        allowFreedPages,
        &allocation
    );
    if (status != OS_EOK) {
        goto exit;
    }
    if (allocation != NULL) {
        if (address % pageSize != 0 || size > SIZE_MAX - (pageSize - 1) ||
            __PMTYPE(placementFlags) != MAPPING_PHYSICAL_FIXED) {
            status = OS_EINVALPARAMS;
            goto exit;
        }
        count = DIVUP(size, pageSize);
        status = SHMViewValidatePhysicalPages(
            allocation->SHM.View,
            allocation->SHM.Offset + address - allocation->Address,
            physicalAddressValues,
            count
        );
        if (status != OS_EOK) {
            goto exit;
        }
    }
    status = __Commit(memorySpace, address, physicalAddressValues, size, pageMask, placementFlags);
exit:
    if (context != NULL) {
        MutexUnlock(&context->UserCopyLock);
    }
    return status;
}

static oserr_t
__GetAndVerifyPhysicalMapping(
        _In_  MemorySpace_t* sourceSpace,
        _In_  vaddr_t        address,
        _In_  int            pageCount,
        _Out_ uintptr_t**    physicalAddressesOut,
        _Out_ int*           pagesRetrievedOut)
{
    uintptr_t* physicalAddresses;
    oserr_t    oserr;
    int        pagesRetrieved;
    int        i;
    TRACE("__GetAndVerifyPhysicalMapping(address=0x%" PRIxIN ", pageCount=%i",
          address, pageCount);

    // The source mapping must be fully committed before cloning, otherwise the
    // cloned mapping can get out of sync.
    physicalAddresses = (uintptr_t*)kmalloc(pageCount * sizeof(uintptr_t));
    if (!physicalAddresses) {
        return OS_EOOM;
    }

    // Read the physical addresses into the array.
    oserr = ArchMmuVirtualToPhysical(sourceSpace, address, pageCount, &physicalAddresses[0], &pagesRetrieved);
    if (oserr != OS_EOK) {
        kfree(physicalAddresses);
        return oserr;
    }

    // Partial clones are not supported. Every source page must be committed.
    TRACE("__GetAndVerifyPhysicalMapping pagesRetrieved=%i", pagesRetrieved);
    for (i = 0; i < pagesRetrieved; i++) {
        if (!physicalAddresses[i]) {
            ERROR("__GetAndVerifyPhysicalMapping offset %i was 0 [0x%" PRIxIN "]",
                  i, address + (i * GetMemorySpacePageSize()));
            oserr = OS_ENOTSUPPORTED;
        }
    }

    *physicalAddressesOut = physicalAddresses;
    *pagesRetrievedOut = pagesRetrieved;
    return oserr;
}

// The mapping flags that choose the memory type of a page: cached RAM (neither
// flag), uncached RAM (MAPPING_NOCACHE) or device registers (both flags).
#define __MEMORY_TYPE_FLAGS (MAPPING_NOCACHE | MAPPING_DEVICE)

/**
 * @brief Read the memory type that a clone of the source pages must use.
 *
 * A clone maps the source's physical pages a second time. If the source pages
 * are uncached, a cached clone would be wrong: a write through it leaves a
 * dirty cache line, and when that line is evicted later it overwrites what was
 * written through the uncached mapping. So the clone takes the memory type of
 * uncached source pages. All source pages must have the same memory type,
 * because one clone has one set of flags.
 *
 * @param sourceSpace Memory space that holds the source pages.
 * @param address Page aligned virtual address of the first source page.
 * @param pageCount Number of committed source pages.
 * @param typeFlagsOut Receives the __MEMORY_TYPE_FLAGS of the source pages.
 *                     Zero means cached RAM.
 * @return OS_EOK, OS_ENOTSUPPORTED if the pages have different memory types,
 *         or the error of the attribute lookup.
 */
static oserr_t
__GetSourceMemoryType(
    _In_  MemorySpace_t* sourceSpace,
    _In_  vaddr_t        address,
    _In_  int            pageCount,
    _Out_ unsigned int*  typeFlagsOut)
{
    size_t       pageSize = GetMemorySpacePageSize();
    unsigned int attributes;
    unsigned int typeFlags = 0;
    int          pagesRetrieved;
    oserr_t      oserr;
    int          i;

    for (i = 0; i < pageCount; i++) {
        oserr = ArchMmuGetPageAttributes(
            sourceSpace,
            address + ((vaddr_t)i * pageSize),
            1,
            &attributes,
            &pagesRetrieved
        );
        if (oserr != OS_EOK) {
            ERROR("__GetSourceMemoryType: ArchMmuGetPageAttributes 0x%" PRIxIN " failed: %u",
                  address + ((vaddr_t)i * pageSize), oserr);
            return oserr;
        }
        if (pagesRetrieved != 1) {
            ERROR("__GetSourceMemoryType: no attributes for 0x%" PRIxIN, address + ((vaddr_t)i * pageSize));
            return OS_ENOENT;
        }

        if (i == 0) {
            typeFlags = attributes & __MEMORY_TYPE_FLAGS;
        } else if ((attributes & __MEMORY_TYPE_FLAGS) != typeFlags) {
            ERROR("__GetSourceMemoryType: 0x%" PRIxIN " has memory type 0x%x, the first page has 0x%x",
                  address + ((vaddr_t)i * pageSize), attributes & __MEMORY_TYPE_FLAGS, typeFlags);
            return OS_ENOTSUPPORTED;
        }
    }

    *typeFlagsOut = typeFlags;
    return OS_EOK;
}

// Who gives back the reference a clone takes on its source allocation.
enum __CloneReference {
    // The source has no tracked allocation (kernel memory). No reference.
    __CloneReferenceNone,
    // __CloneMapping holds the reference. It gives it back on failure.
    __CloneReferenceHeld,
    // The clone's allocation records the source. Freeing that allocation
    // completely, or destroying its context, gives the reference back.
    __CloneReferenceLinked
};

static oserr_t
__CloneMapping(
    _In_        MemorySpace_t* sourceSpace,
    _In_        MemorySpace_t* destinationSpace,
    _In_        vaddr_t        sourceAddress,
    _InOut_Opt_ vaddr_t*       destinationAddress,
    _In_        size_t         length,
    _In_        unsigned int   memoryFlags,
    _In_        unsigned int   placementFlags)
{
    struct MSAllocation* sourceAllocation = NULL;
    vaddr_t              virtualBase = 0;
    int                  pageCount;
    int                  pagesRetrieved;
    uintptr_t*           pages = NULL;
    oserr_t              oserr;
    size_t               pageSize = GetMemorySpacePageSize();
    size_t               pageOffset = sourceAddress % pageSize;
    size_t               mappingLength;
    struct MSAllocation* restricted;
    struct MemorySpaceMapOptions options;
    bool                 allowFreedPages;
    unsigned int         sourceTypeFlags;
    unsigned int         cloneFlags;
    struct MSCloneSource cloneSource = { .ContextID = UUID_INVALID };
    struct MSCloneSource freedSource;
    enum __CloneReference cloneReference = __CloneReferenceNone;
    oserr_t              cleanupStatus;
    oserr_t              recordStatus;

    TRACE("MemorySpaceCloneMapping(sourceSpace=0x%" PRIxIN ", destinationSpace=0x%" PRIxIN
          ", sourceAddress=0x%" PRIxIN ", length=0x%" PRIxIN ", memoryFlags=0x%x)",
          sourceSpace, destinationSpace, sourceAddress, length, memoryFlags);

    if (!sourceSpace || !destinationSpace || !destinationAddress || !length) {
        return OS_EINVALPARAMS;
    }

    // The clone starts at the page that holds sourceAddress, so it must cover
    // the bytes before sourceAddress in that page as well as the requested length.
    if (length > SIZE_MAX - pageOffset - (pageSize - 1)) {
        return OS_EINVALPARAMS;
    }

    mappingLength = DIVUP(length + pageOffset, pageSize) * pageSize;
    pageCount = (int)(mappingLength / pageSize);
    allowFreedPages = false;
    
    oserr = MSAllocationFindSHM(
        __MSContextGet(sourceSpace),
        sourceAddress,
        length,
        allowFreedPages,
        &restricted
    );
    if (oserr != OS_EOK) {
        return oserr;
    }
    
    if (restricted != NULL) {
        oserr = MSMappingCloneOptions(
            restricted,
            sourceAddress,
            length,
            memoryFlags,
            placementFlags,
            &options
        );
        if (oserr != OS_EOK) {
            return oserr;
        }
        pageCount = (int)(options.Length / pageSize);
        oserr = __GetAndVerifyPhysicalMapping(sourceSpace, sourceAddress - pageOffset,
                                              pageCount, &pages, &pagesRetrieved);
        if (oserr != OS_EOK) {
            kfree(pages);
            return oserr;
        }
        if (pagesRetrieved != pageCount) {
            kfree(pages);
            return OS_ENOTSUPPORTED;
        }
        options.Pages = pages;
        oserr = MSMap(destinationSpace, &options, &virtualBase);
        kfree(pages);
        if (oserr == OS_EOK) {
            *destinationAddress = virtualBase + pageOffset;
        }
        return oserr;
    }

    // Increase the source allocation's reference count before cloning, so its
    // owner cannot free the pages while the clone maps them. Allocations outside
    // process memory are untracked, so sourceAllocation can be NULL. The source
    // is remembered by context ID and address, see struct MSCloneSource.
    sourceAllocation = MSAllocationAcquire(__MSContextGet(sourceSpace), sourceAddress);
    if (sourceAllocation != NULL) {
        cloneSource.ContextID = sourceSpace->GroupGlobalHandleID;
        cloneSource.Address = sourceAddress;
        cloneReference = __CloneReferenceHeld;
    }
    // Translate page starts. The MMU preserves the first address's byte offset,
    // which would otherwise become page-table attribute bits when installed.
    oserr = __GetAndVerifyPhysicalMapping(
            sourceSpace,
            sourceAddress - pageOffset,
            pageCount,
            &pages,
            &pagesRetrieved
    );
    if (oserr != OS_EOK) {
        goto exit;
    }

    // Uncached source pages give their memory type to the clone, whatever the
    // caller asked for. For cached source pages the caller's flags are kept.
    oserr = __GetSourceMemoryType(
        sourceSpace,
        sourceAddress - pageOffset,
        pagesRetrieved,
        &sourceTypeFlags
    );
    if (oserr != OS_EOK) {
        goto exit;
    }

    cloneFlags = memoryFlags;
    if (sourceTypeFlags & MAPPING_NOCACHE) {
        cloneFlags = (memoryFlags & ~__MEMORY_TYPE_FLAGS) | sourceTypeFlags;
    }

    oserr = __AllocateVirtualMemory(
        destinationSpace,
        &(struct MemorySpaceMapOptions) {
            .VirtualStart = *destinationAddress,
            .Length = mappingLength,
            .Flags = memoryFlags,
            .PlacementFlags = placementFlags
        },
        &virtualBase
    );
    if (oserr != OS_EOK) {
        virtualBase = 0;
        goto exit;
    }

    // Return the address of the source byte. The SHM path above returns the
    // same address, so callers never add the page offset themselves.
    *destinationAddress = virtualBase + pageOffset;

    // Hand the source reference to the clone's allocation. Only process
    // placements create an allocation record. A clone in kernel memory or at
    // a fixed address has none, so the reference stays with the source until
    // its context is destroyed. That keeps the source owner from unmapping
    // pages that such a clone still maps. It does not keep the frames alive
    // when the source process ends: the frames are freed with its page
    // tables. The kernel user of the clone must remove it before then, as the
    // interrupt layer does (InterruptReleaseProcess, called from
    // MemorySpaceDelete). A clone into another process has no such step yet.
    if (cloneReference == __CloneReferenceHeld) {
        oserr = MSAllocationLink(__MSContextGet(destinationSpace), virtualBase, &cloneSource);
        if (oserr == OS_EOK) {
            cloneReference = __CloneReferenceLinked;
        } else if (oserr == OS_ENOENT) {
            TRACE("MemorySpaceCloneMapping: no allocation record at 0x%" PRIxIN ", source reference kept",
                  virtualBase);
            oserr = OS_EOK;
        } else {
            ERROR("MemorySpaceCloneMapping: MSAllocationLink 0x%" PRIxIN " failed: %u", virtualBase, oserr);
            goto exit;
        }
    }

    oserr = __CommitMapping(
        destinationSpace,
        virtualBase,
        &pages[0],
        pagesRetrieved,
        cloneFlags | MAPPING_PERSISTENT | MAPPING_COMMIT
    );

exit:
    if (pages) {
        kfree(pages);
    }

    if (oserr != OS_EOK) {
        // virtualBase stays 0 until the destination range has been allocated.
        // A failed commit has already cleared the pages it mapped. Remove the
        // allocation record of a process placement, then the virtual range.
        recordStatus = OS_EOK;
        if (virtualBase != 0 && __VMTYPE(placementFlags) == MAPPING_VIRTUAL_PROCESS) {
            recordStatus = MSAllocationFree(
                __MSContextGet(destinationSpace),
                virtualBase,
                mappingLength,
                &freedSource
            );
            if (recordStatus != OS_EOK) {
                // The record, its virtual range and its source reference stay
                // until the destination context is destroyed.
                ERROR("MemorySpaceCloneMapping: MSAllocationFree 0x%" PRIxIN " failed during rollback: %u",
                      virtualBase, recordStatus);
            } else {
                // A linked reference comes back with the freed record. It
                // must be given back here and nowhere else.
                cleanupStatus = MSCloneSourceRelease(&freedSource);
                if (cleanupStatus != OS_EOK) {
                    ERROR("MemorySpaceCloneMapping: MSCloneSourceRelease failed during rollback: %u",
                          cleanupStatus);
                }
            }
        }
        if (virtualBase != 0 && recordStatus == OS_EOK) {
            __FreeVirtualMemory(destinationSpace, virtualBase, mappingLength, memoryFlags, placementFlags);
        }

        // A reference that was never linked is still held here.
        if (cloneReference == __CloneReferenceHeld) {
            cleanupStatus = MSCloneSourceRelease(&cloneSource);
            if (cleanupStatus != OS_EOK) {
                ERROR("MemorySpaceCloneMapping: MSCloneSourceRelease failed during rollback: %u", cleanupStatus);
            }
        }
    }

    TRACE("MemorySpaceCloneMapping returns=%u", oserr);
    return oserr;
}

oserr_t
MemorySpaceCloneMapping(
    _In_        MemorySpace_t* sourceSpace,
    _In_        MemorySpace_t* destinationSpace,
    _In_        vaddr_t        sourceAddress,
    _InOut_Opt_ vaddr_t*       destinationAddress,
    _In_        size_t         length,
    _In_        unsigned int   memoryFlags,
    _In_        unsigned int   placementFlags)
{
    struct MSContext* first;
    struct MSContext* second;
    struct MSContext* temporary;
    oserr_t           status;

    if (sourceSpace == NULL || destinationSpace == NULL || destinationAddress == NULL) {
        return OS_EINVALPARAMS;
    }
    
    first = __MSContextGet(sourceSpace);
    second = __MSContextGet(destinationSpace);
    if (first == second) {
        second = NULL;
    } else if ((uintptr_t)first > (uintptr_t)second) {
        temporary = first;
        first = second;
        second = temporary;
    }
    
    // Lock contexts in address order when a kernel caller clones across two groups.
    if (first != NULL) {
        MutexLock(&first->UserCopyLock);
    }
    if (second != NULL) {
        MutexLock(&second->UserCopyLock);
    }
    
    status = __CloneMapping(
        sourceSpace,
        destinationSpace,
        sourceAddress,
        destinationAddress,
        length,
        memoryFlags,
        placementFlags
    );
    if (second != NULL) {
        MutexUnlock(&second->UserCopyLock);
    }
    if (first != NULL) {
        MutexUnlock(&first->UserCopyLock);
    }
    return status;
}
