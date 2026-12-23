/**
 * MollenOS
 *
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
 *
 * Memory Space Interface
 * - Copying between kernel memory and userspace memory. The user range and
 *   every page in it are checked before anything is copied. The code sync that
 *   a program asks for checks its range in the same way.
 */

#include <arch/mmu.h>
#include <machine.h>
#include "private.h"

bool
MemorySpaceIsUserRange(
    _In_ uintptr_t address,
    _In_ size_t    length)
{
    SystemMemoryMap_t*  map = &GetMachine()->MemoryMap;
    SystemMemoryRange_t ranges[] = { map->UserCode, map->UserHeap, map->ThreadLocal };
    size_t              offset;
    size_t              available;
    size_t              index;

    // The ThreadLocal length is the last valid offset, while code and heap store
    // a byte count. Adjust it so all three ranges can be checked the same way.
    ranges[2].Length++;
    while (length != 0) {
        available = 0;
        
        for (index = 0; index < 3; index++) {
            if (address < ranges[index].Start) {
                continue;
            }
            
            offset = address - ranges[index].Start;
            if (offset < ranges[index].Length) {
                available = ranges[index].Length - offset;
                break;
            }
        }

        if (available == 0) {
            return false;
        }
        
        if (length <= available) {
            return true;
        }

        // The buffer is allowed to continue into the next user region, as long
        // as there is no gap between the two.
        address += available;
        length -= available;
    }
    return true;
}

static oserr_t
__ValidateUserCopyPages(
    _In_ MemorySpace_t*       space,
    _In_ struct MSAllocation* allocation,
    _In_ uintptr_t            pageAddress,
    _In_ size_t               firstPageIndex,
    _In_ size_t               pageCount,
    _In_ bool                 toUser)
{
    size_t       pageSize = GetMemorySpacePageSize();
    size_t       index;
    unsigned int attributes;
    oserr_t      status;

    for (index = 0; index < pageCount; index++) {
        // A set bit in the allocation bitmap means the page has been freed, so
        // it must not be copied.
        if (allocation != NULL && bitmap_bits_set(&allocation->Pages,
                (int)(firstPageIndex + index), 1)) {
            return OS_EINVALPARAMS;
        }

        attributes = 0;
        status = GetMemorySpaceAttributes(
                space,
                pageAddress + index * pageSize,
                pageSize,
                &attributes
        );
        if (status != OS_EOK) {
            if (status == OS_ENOENT) {
                // Report missing pages as invalid parameters.
                return OS_EINVALPARAMS;
            }
            return status;
        }

        // Only committed userspace RAM can be copied. Guard pages and device
        // memory are rejected.
        if ((attributes & (MAPPING_USERSPACE | MAPPING_COMMIT)) != (MAPPING_USERSPACE | MAPPING_COMMIT) ||
            (attributes & (MAPPING_TRAPPAGE | MAPPING_DEVICE))) {
            return OS_EINVALPARAMS;
        }

        // Reject read-only mappings when writing to the user buffer.
        if (toUser && (attributes & MAPPING_READONLY)) {
            return OS_EINVALPARAMS;
        }
    }
    return OS_EOK;
}

// Gives back what __BeginUserAccess took.
static void
__EndUserAccess(
    _In_ struct MSContext*    context,
    _In_ struct MSAllocation* allocation)
{
    if (allocation != NULL) {
        MSAllocationRelease(context, allocation);
    }
    MutexUnlock(&context->UserCopyLock);
}

/**
 * @brief Locks the mappings of the current process and checks a user range.
 *
 * On success the range stays mapped, with the same permissions, until the
 * caller passes the returned values to __EndUserAccess. On failure nothing is
 * held.
 *
 * @param space Current memory space.
 * @param address First byte of the user range.
 * @param length Nonzero number of bytes in the range.
 * @param toUser Whether the range will be written, which read-only pages refuse.
 * @param wait Whether to wait for the lock. Callers that must not block pass false.
 * @param contextOut Receives the locked context.
 * @param allocationOut Receives the referenced allocation, or NULL if the range
 *                      is not tracked by one.
 * @return OS_EOK, OS_EBUSY if the lock is taken and wait is false,
 *         OS_EINVALPARAMS for an invalid range, or a page lookup error.
 */
static oserr_t
__BeginUserAccess(
    _In_  MemorySpace_t*        space,
    _In_  uintptr_t             address,
    _In_  size_t                length,
    _In_  bool                  toUser,
    _In_  bool                  wait,
    _Out_ struct MSContext**    contextOut,
    _Out_ struct MSAllocation** allocationOut)
{
    struct MSContext*    context = __MSContextGet(space);
    struct MSAllocation* allocation;
    size_t               pageSize = GetMemorySpacePageSize();
    size_t               offset = address % pageSize;
    size_t               allocationOffset;
    size_t               pageCount;
    oserr_t              status = OS_EINVALPARAMS;

    if (context == NULL || length - 1 > UINTPTR_MAX - address) {
        return OS_EINVALPARAMS;
    }
    
    if (!MemorySpaceIsUserRange(address, length)) {
        return OS_EINVALPARAMS;
    }

    // All map, unmap and protection changes in this group take this lock as
    // well. We hold it until the last user access is done, which also covers
    // thread pages that are not tracked by an allocation. Callers that must not
    // block (interrupt handlers) only try the lock once.
    if (wait) {
        MutexLock(&context->UserCopyLock);
    } else if (MutexTryLock(&context->UserCopyLock) != OS_EOK) {
        return OS_EBUSY;
    }
    
    allocation = MSAllocationAcquire(context, address);
    if (allocation != NULL) {
        if (!(allocation->Flags & MAPPING_USERSPACE) || address < allocation->Address) {
            goto error;
        }
        
        allocationOffset = address - allocation->Address;
        if (allocationOffset >= allocation->Length) {
            goto error;
        }

        if (length > allocation->Length - allocationOffset) {
            goto error;
        }
    }

    // The last byte was checked above, so length - 1 + offset cannot overflow.
    // We do not round the length up, as that could go past UINTPTR_MAX.
    pageCount = (length - 1 + offset) / pageSize + 1;
    if (pageCount > INT32_MAX) {
        goto error;
    }

    status = __ValidateUserCopyPages(
        space,
        allocation,
        address - offset,
        allocation != NULL ? (address - offset - allocation->Address) / pageSize : 0,
        pageCount,
        toUser
    );
    if (status != OS_EOK) {
        goto error;
    }

    *contextOut = context;
    *allocationOut = allocation;
    return OS_EOK;

error:
    __EndUserAccess(context, allocation);
    return status;
}

static oserr_t
__CopyUser(
    _Out_ void*       destination,
    _In_  const void* source,
    _In_  size_t      length,
    _In_  bool        toUser,
    _In_  bool        wait)
{
    struct MSContext*    context;
    struct MSAllocation* allocation;
    uintptr_t            address = (uintptr_t)(toUser ? destination : source);
    oserr_t              status;

    if (destination == NULL || source == NULL || length == 0) {
        return OS_EINVALPARAMS;
    }

    status = __BeginUserAccess(
        GetCurrentMemorySpace(),
        address,
        length,
        toUser,
        wait,
        &context,
        &allocation
    );
    if (status != OS_EOK) {
        return status;
    }

    // Copy through the active mappings, so the RAM keeps its original cache
    // attributes. The architecture routines only touch the checked bytes, and
    // they never fault in pages.
    if (toUser) {
        ArchCopyToUser(destination, source, length);
    } else {
        ArchCopyFromUser(destination, source, length);
    }
    __EndUserAccess(context, allocation);
    return OS_EOK;
}

oserr_t
MemorySpaceCopyFromUser(
    _Out_ void*       kernelBuffer,
    _In_  const void* userBuffer,
    _In_  size_t      length)
{
    bool toUser = false;
    bool wait = true;
    return __CopyUser(kernelBuffer, userBuffer, length, toUser, wait);
}

oserr_t
MemorySpaceCopyToUser(
    _Out_ void*       userBuffer,
    _In_  const void* kernelBuffer,
    _In_  size_t      length)
{
    bool toUser = true;
    bool wait = true;
    return __CopyUser(userBuffer, kernelBuffer, length, toUser, wait);
}

oserr_t
MemorySpaceTryCopyToUser(
    _Out_ void*       userBuffer,
    _In_  const void* kernelBuffer,
    _In_  size_t      length)
{
    bool toUser = true;
    bool wait = false;
    return __CopyUser(userBuffer, kernelBuffer, length, toUser, wait);
}

oserr_t
MemorySpaceSyncUserCode(
    _In_ const void* userBuffer,
    _In_ size_t      length)
{
    MemorySpace_t*       space = GetCurrentMemorySpace();
    struct MSContext*    context;
    struct MSAllocation* allocation;
    bool                 toUser = false;
    bool                 wait = true;
    oserr_t              status;

    if (userBuffer == NULL || length == 0) {
        return OS_EINVALPARAMS;
    }

    status = __BeginUserAccess(
        space,
        (uintptr_t)userBuffer,
        length,
        toUser,
        wait,
        &context,
        &allocation
    );
    if (status != OS_EOK) {
        return status;
    }

    ArchMmuSyncCode(space, (uintptr_t)userBuffer, length);
    __EndUserAccess(context, allocation);
    return OS_EOK;
}
