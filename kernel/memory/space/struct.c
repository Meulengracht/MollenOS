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
#include <handles/global.h>
#include <handles/handle.h>
#include <heap.h>
#include <interrupts/group.h>
#include <machine.h>
#include <string.h>
#include "private.h"

MemorySpace_t*
MemorySpaceNew(
        _In_ unsigned int flags)
{
    uintptr_t      threadRegionStart;
    size_t         threadRegionSize;
    MemorySpace_t* memorySpace;
    TRACE("__NewMemorySpace(flags=0x%x)", flags);

    memorySpace = (MemorySpace_t*)kmalloc(sizeof(MemorySpace_t));
    if (!memorySpace) {
        return NULL;
    }
    memset((void*)memorySpace, 0, sizeof(MemorySpace_t));

    threadRegionStart = GetMachine()->MemoryMap.ThreadLocal.Start;
    threadRegionSize  = GetMachine()->MemoryMap.ThreadLocal.Length + 1;

    memorySpace->Flags               = flags;
    memorySpace->ParentHandle        = UUID_INVALID;
    memorySpace->GroupGlobalHandleID = UUID_INVALID;
    DynamicMemoryPoolConstruct(
            &memorySpace->ThreadMemory,
            threadRegionStart,
            threadRegionSize,
            GetMemorySpacePageSize()
    );
    return memorySpace;
}

void
MemorySpaceDelete(
        _In_ MemorySpace_t* memorySpace)
{
    if (!memorySpace) {
        return;
    }

    // Kernel clones of a process's pages must be gone before its frames are
    // freed. The interrupt layer runs handlers from such clones, so it lets go
    // of everything the process holds there first. Only the root space frees
    // the process's shared frames, and it is deleted after every thread space,
    // as each of those holds a reference to it (ParentHandle).
    if (memorySpace->ParentHandle == UUID_INVALID && memorySpace->GroupGlobalHandleID != UUID_INVALID) {
        InterruptReleaseProcess(memorySpace->GroupGlobalHandleID);
    }

    DynamicMemoryPoolDestroy(&memorySpace->ThreadMemory);
    ArchMmuDestroyVirtualSpace(memorySpace);

    if (memorySpace->GroupGlobalHandleID != UUID_INVALID) {
        ReleaseGlobalHandle(memorySpace->GroupGlobalHandleID);
    }
    
    // CreateMemorySpace added this kernel reference to the root space. Release
    // it without consulting the current process, which may be the janitor's.
    if (memorySpace->ParentHandle != UUID_INVALID) {
        ReleaseGlobalHandle(memorySpace->ParentHandle);
    }
    kfree(memorySpace);
}
