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
 * - Copying between kernel memory and userspace memory. Only the addresses are
 *   checked before a copy. The CPU checks each page during the copy. When a page
 *   cannot be used, the page fault handler fills it or ends the copy with an
 *   error (MemorySpaceResolveCopyFault).
 * - A copy takes no lock. Other threads can change the mappings meanwhile. An
 *   unmap frees a page only after no core can reach it any more.
 * - The copy for interrupt handlers and the code sync still check every page
 *   first, and hold the lock of the mappings until they are done.
 */

#include <arch/mmu.h>
#include <arch/utils.h>
#include <debug.h>
#include <machine.h>
#include <string.h>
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
    _In_ MemorySpace_t* space,
    _In_ uintptr_t      pageAddress,
    _In_ size_t         pageCount,
    _In_ bool           toUser)
{
    size_t       pageSize = GetMemorySpacePageSize();
    size_t       index;
    unsigned int attributes;
    oserr_t      status;

    for (index = 0; index < pageCount; index++) {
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
        // memory are rejected, and so is a page that is not mapped, as it has
        // none of these attributes.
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

// Checks the addresses of a range. A kernel thread has no process, so it has no user memory.
// A range that goes past the last address is refused too.
static bool
__IsRangeOfProcess(
    _In_ MemorySpace_t* space,
    _In_ uintptr_t      address,
    _In_ size_t         length)
{
    if (space == NULL || space->GroupGlobalHandleID == UUID_INVALID) {
        return false;
    }
    return MemorySpaceIsUserRange(address, length);
}

/**
 * @brief Locks the mappings of the current process and checks a user range.
 *
 * On success UserCopyLock of the returned context is held. The caller must keep
 * it until the last access to the range is done, and then unlock it. The lock is
 * the only thing that keeps the checked pages mapped with the same permissions.
 * On failure nothing is held.
 *
 * @param space Current memory space.
 * @param address First byte of the user range.
 * @param length Nonzero number of bytes in the range.
 * @param toUser Whether the range will be written, which read-only pages refuse.
 * @param wait Whether to wait for the lock. Callers that must not block pass false.
 * @param contextOut Receives the locked context.
 * @return OS_EOK, OS_EBUSY if the lock is taken and wait is false,
 *         OS_EINVALPARAMS for an invalid range, or a page lookup error.
 */
static oserr_t
__BeginUserAccess(
    _In_  MemorySpace_t*     space,
    _In_  uintptr_t          address,
    _In_  size_t             length,
    _In_  bool               toUser,
    _In_  bool               wait,
    _Out_ struct MSContext** contextOut)
{
    struct MSContext* context;
    size_t            pageSize = GetMemorySpacePageSize();
    size_t            offset = address % pageSize;
    size_t            pageCount;
    oserr_t           status;

    if (!__IsRangeOfProcess(space, address, length)) {
        return OS_EINVALPARAMS;
    }
    context = __MSContextGet(space);

    // Every change of a user page table entry of this process takes this lock:
    // map, clone, commit, unmap and protection changes. So a page that passes
    // the check below stays as it is while we hold the lock, and no thread can
    // free it during the copy. Callers that must not block (interrupt handlers)
    // only try the lock once.
    if (wait) {
        MutexLock(&context->UserCopyLock);
    } else if (MutexTryLock(&context->UserCopyLock) != OS_EOK) {
        return OS_EBUSY;
    }

    // The last byte was checked above, so length - 1 + offset cannot overflow.
    // We do not round the length up, as that could go past UINTPTR_MAX.
    pageCount = (length - 1 + offset) / pageSize + 1;
    status = __ValidateUserCopyPages(space, address - offset, pageCount, toUser);
    if (status != OS_EOK) {
        MutexUnlock(&context->UserCopyLock);
        return status;
    }

    *contextOut = context;
    return OS_EOK;
}

oserr_t
MemorySpaceCopyFromUser(
    _Out_ void*       kernelBuffer,
    _In_  const void* userBuffer,
    _In_  size_t      length)
{
    bool    mayFill = true;
    oserr_t status;

    if (kernelBuffer == NULL || userBuffer == NULL || length == 0) {
        return OS_EINVALPARAMS;
    }

    if (!__IsRangeOfProcess(GetCurrentMemorySpace(), (uintptr_t)userBuffer, length)) {
        return OS_EINVALPARAMS;
    }

    // The caller must never use the first half of a structure.
    status = ArchCopyFromUser(kernelBuffer, userBuffer, length, mayFill);
    if (status != OS_EOK) {
        memset(kernelBuffer, 0, length);
    }
    return status;
}

oserr_t
MemorySpaceCopyToUser(
    _Out_ void*       userBuffer,
    _In_  const void* kernelBuffer,
    _In_  size_t      length)
{
    bool mayFill = true;

    if (userBuffer == NULL || kernelBuffer == NULL || length == 0) {
        return OS_EINVALPARAMS;
    }

    if (!__IsRangeOfProcess(GetCurrentMemorySpace(), (uintptr_t)userBuffer, length)) {
        return OS_EINVALPARAMS;
    }
    return ArchCopyToUser(userBuffer, kernelBuffer, length, mayFill);
}

oserr_t
MemorySpaceTryCopyToUser(
    _Out_ void*       userBuffer,
    _In_  const void* kernelBuffer,
    _In_  size_t      length)
{
    struct MSContext* context;
    bool              toUser = true;
    bool              wait = false;
    bool              mayFill = false;
    oserr_t           status;

    if (userBuffer == NULL || kernelBuffer == NULL || length == 0) {
        return OS_EINVALPARAMS;
    }

    status = __BeginUserAccess(
        GetCurrentMemorySpace(),
        (uintptr_t)userBuffer,
        length,
        toUser,
        wait,
        &context
    );
    if (status != OS_EOK) {
        return status;
    }

    // Filling a page can sleep, and it takes the lock that is held here.
    status = ArchCopyToUser(userBuffer, kernelBuffer, length, mayFill);
    MutexUnlock(&context->UserCopyLock);
    return status;
}

bool
MemorySpaceResolveCopyFault(
    _In_ Context_t* context,
    _In_ uintptr_t  address,
    _In_ bool       isWrite,
    _In_ bool       mayFill)
{
    size_t       pageSize = GetMemorySpacePageSize();
    unsigned int attributes = 0;
    oserr_t      status;

    // A page without a mapping has no attributes, and without a page table it is an error.
    // The copy ends in both cases, and its caller reports that.
    status = GetMemorySpaceAttributes(GetCurrentMemorySpace(), address, pageSize, &attributes);
    if (status != OS_EOK || !(attributes & MAPPING_USERSPACE)) {
        return false;
    }

    if (isWrite && (attributes & MAPPING_READONLY)) {
        return false;
    }

    // The page is there and allows the access, so this core used an old translation.
    if (attributes & MAPPING_COMMIT) {
        CpuInvalidateMemoryCache((void*)address, pageSize);
        return true;
    }

    // The page is reserved. It is filled as for the program itself. This refuses a guard page,
    // a page that only a handler of the program can fill, and a page that was freed.
    return mayFill && DebugPageFault(context, address) == OSPAGEFAULT_RESULT_MAPPED;
}

oserr_t
MemorySpaceSyncUserCode(
    _In_ const void* userBuffer,
    _In_ size_t      length)
{
    MemorySpace_t*    space = GetCurrentMemorySpace();
    struct MSContext* context;
    bool              toUser = false;
    bool              wait = true;
    oserr_t           status;

    if (userBuffer == NULL || length == 0) {
        return OS_EINVALPARAMS;
    }

    status = __BeginUserAccess(
        space,
        (uintptr_t)userBuffer,
        length,
        toUser,
        wait,
        &context
    );
    if (status != OS_EOK) {
        return status;
    }

    ArchMmuSyncCode(space, (uintptr_t)userBuffer, length);
    MutexUnlock(&context->UserCopyLock);
    return OS_EOK;
}
