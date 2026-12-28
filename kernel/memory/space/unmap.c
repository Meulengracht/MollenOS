/**
 * Copyright 2023, Philip Meulengracht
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
 */

#include <arch/mmu.h>
#include <debug.h>
#include <heap.h>
#include <machine.h>
#include <utils/range.h>
#include "private.h"

// The most pages that __ClearPhysicalPages clears in one step. This bounds its
// list of physical addresses to 32 KiB with 8 byte addresses. A list for a whole
// range could be larger than the largest allocation that kmalloc supports.
#define __CLEAR_BATCH_PAGES 4096

static oserr_t
__ClearPhysicalPages(
    _In_ MemorySpace_t* memorySpace,
    _In_ vaddr_t        address,
    _In_ size_t         size)
{
    paddr_t* addresses;
    oserr_t  oserr = OS_EOK;
    size_t   pageSize = GetMemorySpacePageSize();
    size_t   batchSize;
    int      pagesLeft;
    int      batchPages;
    int      pagesCleared;
    int      pagesFreed;
    TRACE("__ClearPhysicalPages(memorySpace=0x%" PRIxIN ", address=0x%" PRIxIN ", size=0x%" PRIxIN ")",
          memorySpace, address, size);

    pagesLeft = DIVUP(size, pageSize);
    batchPages = pagesLeft;
    if (batchPages > __CLEAR_BATCH_PAGES) {
        batchPages = __CLEAR_BATCH_PAGES;
    }

    // Allocate the buffer for physical page addresses. Every batch uses it.
    addresses = kmalloc(sizeof(paddr_t) * batchPages);
    if (!addresses) {
        oserr = OS_EOOM;
        goto exit;
    }

    // An error ends the loop. Later batches are left as they are.
    while (pagesLeft > 0 && oserr == OS_EOK) {
        // The last batch can be shorter than the others.
        if (batchPages > pagesLeft) {
            batchPages = pagesLeft;
        }
        batchSize = (size_t)batchPages * pageSize;
        pagesCleared = 0;
        pagesFreed = 0;

        // Clear page table entries before freeing the physical pages.
        oserr = ArchMmuClearVirtualPages(
                memorySpace,
                address,
                batchPages,
                &addresses[0],
                &pagesFreed,
                &pagesCleared
        );
        if (pagesCleared) {
            // Flush stale translations on all CPUs before these pages are reused.
            MSSync(memorySpace, address, batchSize);

            // Free the physical pages.
            if (pagesFreed) {
                FreePhysicalMemory(pagesFreed, &addresses[0]);
            }
        }
        address += batchSize;
        pagesLeft -= batchPages;
    }
    kfree(addresses);

exit:
    TRACE("__ClearPhysicalPages returns=%u", oserr);
    return oserr;
}

static oserr_t
__ClearSHMPages(
    _In_ MemorySpace_t* memorySpace,
    _In_ vaddr_t        address,
    _In_ size_t         length)
{
    size_t       pageSize = GetMemorySpacePageSize();
    int          remaining = (int)(length / pageSize);
    int          cleared;
    int          freed;
    unsigned int attributes;
    oserr_t      status;
    oserr_t      queryStatus;

    while (remaining != 0) {
        status = ArchMmuClearVirtualPages(memorySpace, address, remaining, NULL, &freed, &cleared);
        assert(freed == 0);
        if (cleared != 0) {
            MSSync(memorySpace, address, (size_t)cleared * pageSize);
            address += (size_t)cleared * pageSize;
            remaining -= cleared;
        }
        if (status == OS_EOK) {
            return OS_EOK;
        }
        if (status != OS_ENOENT && status != OS_EINCOMPLETE) {
            return status;
        }
        if (remaining == 0) {
            return status;
        }
        // A previous partial unmap or failed map may leave empty slots.
        // Skip only an absent page, never a failed removal of a live mapping.
        attributes = 0;
        queryStatus = GetMemorySpaceAttributes(memorySpace, address, pageSize, &attributes);
        if (queryStatus != OS_ENOENT && (queryStatus != OS_EOK || attributes != 0)) {
            return status;
        }
        address += pageSize;
        remaining--;
    }
    return OS_EOK;
}

oserr_t
MSUnmap(
    _In_ MemorySpace_t* memorySpace,
    _In_ vaddr_t        address,
    _In_ size_t         length)
{
    struct MSContext*    context;
    struct MSAllocation* allocation;
    vaddr_t              startAddress;
    size_t               pageOffset;
    size_t               codeLength = 0;
    oserr_t              oserr;
    bool                 incomplete = false;
    bool                 cleared = false;
    size_t               pageSize = GetMemorySpacePageSize();
    struct MSAllocation* restricted;
    struct MSCloneSource cloneSource = { .ContextID = UUID_INVALID };
    oserr_t              releaseStatus;
    bool                 allowFreedPages;

    TRACE("MemorySpaceUnmap(memorySpace=0x%" PRIxIN ", address=0x%" PRIxIN ", size=0x%" PRIxIN ")",
          memorySpace, address, size);

    if (memorySpace == NULL) {
        return OS_EINVALPARAMS;
    }

    context = __MSContextGet(memorySpace);
    
    allowFreedPages = true;
    oserr = MSAllocationFindSHM(
        context,
        address,
        length,
        allowFreedPages,
        &restricted
    );
    if (oserr != OS_EOK) {
        return oserr;
    }

    if (restricted != NULL) {
        if (address % pageSize != 0 || length > SIZE_MAX - (pageSize - 1)) {
            return OS_EINVALPARAMS;
        }

        length = DIVUP(length, pageSize) * pageSize;
        if (!RangeContains(restricted->Address, restricted->Length, address, length)) {
            return OS_EINVALPARAMS;
        }

        if (restricted->References != 1) {
            return OS_ELINKS;
        }

        // Clear PTEs and synchronize before releasing the allocation's view.
        oserr = __ClearSHMPages(memorySpace, address, length);
        if (oserr != OS_EOK) {
            return oserr;
        }
        cleared = true;
    } else {
        // A cloned mapping returns the address of the source byte, which can
        // be inside a page. Unmap every page that the byte range touches.
        pageOffset = address % pageSize;
        if (length > SIZE_MAX - pageOffset - (pageSize - 1)) {
            return OS_EINVALPARAMS;
        }
        
        address -= pageOffset;
        length = DIVUP(length + pageOffset, pageSize) * pageSize;
    }

    startAddress = address;
    allocation = MSAllocationLookup(context, address);
    if (allocation != NULL) {
        startAddress = allocation->Address;
        if (allocation->Flags & MAPPING_XHWSYNC) {
            // Read the flag now, as the free below can delete the record. The
            // free refuses a range that goes past the end of the allocation.
            codeLength = length;
        }
        oserr = MSAllocationFree(
            context,
            address,
            length,
            &cloneSource
        );
        if (oserr != OS_EOK) {
            // Linked allocations still use the physical pages and cannot be freed.
            // An incomplete free can continue with unmapping the requested range.
            if (oserr != OS_EINCOMPLETE) {
                return oserr;
            }
            incomplete = true;
        }
    }

    // Code was written through these pages, and another mapping executes it. The
    // writer is done now, so make the code ready to be executed. This must happen
    // before the entries are cleared, as they tell which memory was written.
    if (codeLength != 0) {
        ArchMmuSyncCode(memorySpace, address, codeLength);
    }

    // Skip physical-page cleanup when the SHM path already cleared the mapping.
    oserr = cleared ? OS_EOK : __ClearPhysicalPages(memorySpace, address, length);
    if (oserr != OS_EOK) {
        // A clone whose pages may still be mapped keeps its source reference,
        // so the source owner cannot free the pages under it.
        WARNING("__FreeMapping: clearing the pages at 0x%" PRIxIN ", 0x%" PRIxIN " bytes failed: %u",
                address, length, oserr);
        return oserr;
    }

    // A completely freed clone gives its source reference back, now that its
    // pages are no longer mapped. A failure leaves one reference too many on
    // the source, which only keeps the source from being unmapped.
    releaseStatus = MSCloneSourceRelease(&cloneSource);
    if (releaseStatus != OS_EOK) {
        ERROR("MSUnmap: MSCloneSourceRelease context %u, address 0x%" PRIxIN " failed: %u",
              cloneSource.ContextID, cloneSource.Address, releaseStatus);
    }

    if (incomplete) {
        // Keep the virtual region until the entire allocation has been freed.
        // Report the partial free to the caller.
        oserr = OS_EINCOMPLETE;
        goto exit;
    }

    // On a complete free, use the allocation's start address to release
    // the full virtual region. For a stack this includes the guard page.
    if (context != NULL && DynamicMemoryPoolContains(&context->Heap, startAddress)) {
        DynamicMemoryPoolFree(&context->Heap, startAddress);
    } else if (StaticMemoryPoolContains(&GetMachine()->GlobalAccessMemory, startAddress)) {
        StaticMemoryPoolFree(&GetMachine()->GlobalAccessMemory, startAddress);
    } else if (DynamicMemoryPoolContains(&memorySpace->ThreadMemory, startAddress)) {
        DynamicMemoryPoolFree(&memorySpace->ThreadMemory, startAddress);
    }

exit:
    return oserr;
}

oserr_t
MemorySpaceUnmap(
    _In_ MemorySpace_t* memorySpace,
    _In_ vaddr_t address,
    _In_ size_t length)
{
    struct MSContext* context;
    oserr_t           status;

    if (memorySpace == NULL) {
        return OS_EINVALPARAMS;
    }
    
    // Serialize the changes in every space in the group. A user copy takes no lock. It
    // is safe as MSUnmap frees a page only after no core can reach it any more.
    context = __MSContextGet(memorySpace);
    if (context != NULL) {
        MutexLock(&context->UserCopyLock);
    }
    
    status = MSUnmap(memorySpace, address, length);
    
    if (context != NULL) {
        MutexUnlock(&context->UserCopyLock);
    }
    return status;
}
