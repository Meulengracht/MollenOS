/**
 * Copyright 2017, Philip Meulengracht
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
 * Memory system calls. Token attachment and changes to an existing shared-memory
 * handle use kernel copies of user structures. Calls that inspect another thread's
 * space require CAPABILITY_MEMORYSPACE_MANAGEMENT and hold a thread reference
 * until they have finished reading or mapping that space.
 */

#define __MODULE "sc_mem"
//#define __TRACE

#include <arch/utils.h>
#include <os/memory_space.h>
#include <os/types/shm.h>
#include <os/types/syscall.h>
#include <capabilities.h>
#include <debug.h>
#include <handles/handle.h>
#include <handles/global.h>
#include <heap.h>
#include <memoryspace.h>
#include <shm/shm.h>
#include <shm/view.h>
#include <threading.h>
#include <string.h>

static void
__ConvertToKernelMemoryFlags(
        _In_  unsigned int  userFlags,
        _Out_ unsigned int* memoryFlagsOut,
        _Out_ unsigned int* placementFlagsOut)
{
    unsigned int memoryFlags    = MAPPING_USERSPACE;
    unsigned int placementFlags = 0;

    // Convert flags from memory domain to memory space domain
    if (userFlags & MEMORY_COMMIT)       { memoryFlags |= MAPPING_COMMIT; }
    if (userFlags & MEMORY_CLEAN)        { memoryFlags |= MAPPING_CLEAN; }

    if (userFlags & MEMORY_FIXED)        { placementFlags |= MAPPING_VIRTUAL_FIXED; }
    else                                 { placementFlags |= MAPPING_VIRTUAL_PROCESS; }

    if (userFlags & MEMORY_STACK)        { memoryFlags |= MAPPING_STACK; }

    //if (!(userFlags & MEMORY_WRITE))   { memoryFlags |= MAPPING_READONLY; }
    if (userFlags & MEMORY_EXECUTABLE)   { memoryFlags |= MAPPING_EXECUTABLE; }

    *memoryFlagsOut = memoryFlags;
    *placementFlagsOut = placementFlags;
}

static unsigned int
__ConvertToUserMemoryFlags(
        _In_ unsigned int memoryFlags)
{
    unsigned int flags = MEMORY_READ;

    if (memoryFlags & MAPPING_COMMIT)      { flags |= MEMORY_COMMIT; }
    if (memoryFlags & MAPPING_NOCACHE)     { flags |= MEMORY_UNCHACHEABLE; }
    if (!(memoryFlags & MAPPING_READONLY)) { flags |= MEMORY_WRITE; }
    if (memoryFlags & MAPPING_EXECUTABLE)  { flags |= MEMORY_EXECUTABLE; }
    if (memoryFlags & MAPPING_ISDIRTY)     { flags |= MEMORY_DIRTY; }

    return flags;
}

static oserr_t
__PerformAllocation(
        _In_  MemorySpace_t* memorySpace,
        _In_  void*          hint,
        _In_  size_t         length,
        _In_  unsigned int   memoryFlags,
        _In_  unsigned int   placementFlags,
        _Out_ void**         memoryOut)
{
    uintptr_t  allocatedAddress;
    int        pageCount;
    uintptr_t* pages;
    oserr_t    oserr;

    pageCount = DIVUP(length, GetMemorySpacePageSize());
    pages     = kmalloc(sizeof(uintptr_t) * pageCount);
    if (!pages) {
        WARNING("__PerformAllocation: cannot allocate size 0x%" PRIxIN ", page count %i", length, pageCount);
        return OS_EOOM;
    }

    oserr = MemorySpaceMap(
            memorySpace,
            &(struct MemorySpaceMapOptions) {
                .VirtualStart = (vaddr_t)hint,
                .Pages = pages,
                .Length = length,
                .Mask = __MASK,
                .Flags = memoryFlags,
                .PlacementFlags = placementFlags
            },
            &allocatedAddress
    );
    if (oserr == OS_EOK) {
        *memoryOut = (void*)allocatedAddress;
    }
    kfree(pages);
    return oserr;
}

oserr_t
ScMemoryAllocate(
    _In_      void*        hint,
    _In_      size_t       length,
    _In_      unsigned int flags,
    _Out_     void**       memoryOut)
{
    unsigned int   memoryFlags;
    unsigned int   placementFlags;
    MemorySpace_t* memorySpace;
    oserr_t        oserr;
    TRACE("ScMemoryAllocate(length=0x%" PRIxIN ", flags=%u)", length, flags);
    
    if (!length || !memoryOut) {
        return OS_EINVALPARAMS;
    }

    // Uncached pages of ordinary memory need cache work when they are handed
    // over and when they are freed, and this call does not do it. Without it,
    // cache lines that an earlier user of the pages left behind can later
    // overwrite the caller's data with the earlier user's bytes. A clone with
    // this flag would map cached pages a second time as uncached. Uncached
    // memory comes from the DMA calls instead.
    if (flags & MEMORY_UNCHACHEABLE) {
        WARNING("ScMemoryAllocate: MEMORY_UNCHACHEABLE is not supported, flags 0x%x", flags);
        return OS_ENOTSUPPORTED;
    }

    memorySpace = GetCurrentMemorySpace();
    __ConvertToKernelMemoryFlags(
            flags,
            &memoryFlags,
            &placementFlags
    );

    // Is user requesting a clone operation or just a normal allocation
    if (flags & MEMORY_CLONE) {
        uintptr_t allocatedAddress;

        if (!hint) {
            return OS_EINVALPARAMS;
        }

        oserr = MemorySpaceCloneMapping(
                memorySpace,
                memorySpace,
                (vaddr_t)hint,
                &allocatedAddress,
                length,
                memoryFlags,
                placementFlags
        );
        if (oserr == OS_EOK) {
            *memoryOut = (void*)allocatedAddress;
        }
    } else {
        oserr = __PerformAllocation(memorySpace, hint, length, memoryFlags, placementFlags, memoryOut);
    }
    TRACE("ScMemoryAllocate returns=0x%" PRIxIN, *memoryOut);
    return oserr;
}

oserr_t
ScMemoryFree(
    _In_ uintptr_t address,
    _In_ size_t    length)
{
    TRACE("ScMemoryFree(address=0x%" PRIxIN ", length=0x%" PRIxIN ")", address, length);
    if (!address || !length) {
        return OS_EINVALPARAMS;
    }
    return MemorySpaceUnmap(GetCurrentMemorySpace(), address, length);
}

oserr_t
ScMemoryProtect(
    _In_  void*         memoryPointer,
    _In_  size_t        length,
    _In_  unsigned int  flags,
    _Out_ unsigned int* previousFlags)
{
    unsigned int protection = 0;
    unsigned int previous;
    oserr_t      oserr;

    if (!memoryPointer || !length) {
        return OS_EOK;
    }

    // The range must be userspace memory. The memory space also checks that each
    // page is a userspace page, but kernel addresses are rejected here first.
    if (!MemorySpaceIsUserRange((uintptr_t)memoryPointer, length)) {
        return OS_EINVALPARAMS;
    }

    // Callers pass MEMORY_* flags. Only write and execute access can be changed.
    // The memory space keeps all other attributes of each page.
    if (!(flags & MEMORY_WRITE))     { protection |= MAPPING_READONLY; }
    if (flags & MEMORY_EXECUTABLE)   { protection |= MAPPING_EXECUTABLE; }

    oserr = MemorySpaceChangeProtection(
        GetCurrentMemorySpace(),
        (uintptr_t)memoryPointer,
        length,
        protection,
        &previous
    );
    if (oserr != OS_EOK) {
        return oserr;
    }

    if (previousFlags == NULL) {
        return OS_EOK;
    }
    previous = __ConvertToUserMemoryFlags(previous);
    return MemorySpaceCopyToUser(previousFlags, &previous, sizeof(previous));
}

oserr_t
ScMemoryQueryAllocation(
        _In_ void*                 memoryPointer,
        _In_ OSMemoryDescriptor_t* descriptor)
{
    oserr_t osStatus;

    if (!memoryPointer || !descriptor) {
        return OS_EINVALPARAMS;
    }

    osStatus = MemorySpaceQuery(GetCurrentMemorySpace(), (vaddr_t)memoryPointer, descriptor);
    if (osStatus != OS_EOK) {
        return osStatus;
    }

    descriptor->Attributes = __ConvertToUserMemoryFlags(descriptor->Attributes);
    return OS_EOK;
}

oserr_t
ScMemoryQueryAttributes(
        _In_ void*         memoryPointer,
        _In_ size_t        length,
        _In_ unsigned int* attributesArray)
{
    MemorySpace_t* memorySpace = GetCurrentMemorySpace();
    int            entries = DIVUP(length, GetMemorySpacePageSize());
    uintptr_t      address = (uintptr_t)memoryPointer;
    oserr_t        osStatus;
    int            i;

    if (!address || !entries || !attributesArray) {
        return OS_EINVALPARAMS;
    }

    osStatus = GetMemorySpaceAttributes(memorySpace, address, length, attributesArray);
    if (osStatus != OS_EOK) {
        return osStatus;
    }

    for (i = 0; i < entries; i++) {
        attributesArray[i] = __ConvertToUserMemoryFlags(attributesArray[i]);
    }
    return OS_EOK;
}

oserr_t
ScSHMCreate(
    _In_ SHM_t*       shm,
    _In_ SHMHandle_t* handle)
{
    return SHMCreate(shm, handle);
}

oserr_t
ScSHMAttach(
        _In_ uuid_t       shmID,
        _In_ SHMHandle_t* handle)
{
    SHMHandle_t result;
    oserr_t     status;

    status = SHMAttach(shmID, &result);
    if (status != OS_EOK) {
        return status;
    }
    status = MemorySpaceCopyToUser(handle, &result, sizeof(SHMHandle_t));
    if (status != OS_EOK) {
        DestroyHandle(result.ID);
    }
    return status;
}

oserr_t
ScSHMAttachToken(
    _In_  const GrantToken_t* token,
    _Out_ SHMHandle_t*        handle)
{
    GrantToken_t tokenCopy;
    SHMHandle_t  result;
    oserr_t      status;

    status = MemorySpaceCopyFromUser(&tokenCopy, token, sizeof(GrantToken_t));
    if (status != OS_EOK) {
        return status;
    }

    status = SHMAttachToken(&tokenCopy, NULL, &result);
    if (status != OS_EOK) {
        return status;
    }

    status = MemorySpaceCopyToUser(handle, &result, sizeof(SHMHandle_t));
    if (status != OS_EOK) {
        DestroyHandle(result.ID);
    }
    return status;
}

oserr_t
ScSHMDetach(
    _In_ SHMHandle_t* handle)
{
    SHMHandle_t handleCopy;
    oserr_t     status;
    oserr_t     copyStatus;

    status = MemorySpaceCopyFromUser(&handleCopy, handle, sizeof(SHMHandle_t));
    if (status != OS_EOK) {
        return status;
    }

    status = SHMDetach(&handleCopy);
    
    // Preserve partial cleanup progress so a retry does not repeat a drop.
    copyStatus = MemorySpaceCopyToUser(
        handle,
        &handleCopy,
        sizeof(SHMHandle_t)
    );
    return copyStatus == OS_EOK ? status : copyStatus;
}

oserr_t
ScSHMMetrics(
        _In_  uuid_t   shmID,
        _Out_ int*     sgCountOut,
        _Out_ SHMSG_t* sgOut)
{
    return SHMBuildSG(shmID, sgCountOut, sgOut);
}

oserr_t
ScSHMMap(
    _In_ SHMHandle_t* handle,
    _In_ size_t       offset,
    _In_ size_t       length,
    _In_ unsigned int flags)
{
    SHMHandle_t handleCopy;
    oserr_t     status;

    status = MemorySpaceCopyFromUser(&handleCopy, handle, sizeof(SHMHandle_t));
    if (status != OS_EOK) {
        return status;
    }

    status = SHMMap(&handleCopy, offset, length, flags);
    if (status != OS_EOK) {
        return status;
    }

    status = MemorySpaceCopyToUser(handle, &handleCopy, sizeof(SHMHandle_t));
    if (status != OS_EOK) {
        (void)SHMUnmap(
            &handleCopy,
            (vaddr_t)handleCopy.Buffer,
            handleCopy.Length
        );
    }
    return status;
}

oserr_t
ScSHMCommit(
    _In_ SHMHandle_t* handle,
    _In_ void*        address,
    _In_ size_t       length)
{
    SHMHandle_t handleCopy;
    oserr_t     status;

    status = MemorySpaceCopyFromUser(
        &handleCopy,
        handle,
        sizeof(SHMHandle_t)
    );
    if (status != OS_EOK) {
        return status;
    }
    
    return SHMCommit(
        handleCopy.ID,
        handleCopy.Buffer,
        address,
        length
    );
}

oserr_t
ScSHMUnmap(
    _In_ SHMHandle_t* handle,
    _In_ void*        address,
    _In_ size_t       length)
{
    SHMHandle_t handleCopy;
    oserr_t     status;
    oserr_t     copyStatus;

    status = MemorySpaceCopyFromUser(
        &handleCopy,
        handle,
        sizeof(SHMHandle_t)
    );
    if (status != OS_EOK) {
        return status;
    }

    status = SHMUnmap(&handleCopy, (vaddr_t)address, length);
    
    copyStatus = MemorySpaceCopyToUser(
        handle,
        &handleCopy,
        sizeof(SHMHandle_t)
    );
    return copyStatus == OS_EOK ? status : copyStatus;
}

oserr_t
ScCreateMemorySpace(
    _In_  unsigned int               flags,
    _Out_ MemorySpaceCreateResult_t* resultOut)
{
    MemorySpaceCreateResult_t result;
    oserr_t                   oserr;

    if (resultOut == NULL) {
        return OS_EUNKNOWN;
    }
    
    oserr = CapabilityVerify(CAPABILITY_MEMORYSPACE_MANAGEMENT);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = CreateMemorySpace(
        flags | MEMORY_SPACE_APPLICATION,
        &result.Handle,
        &result.SecurityGroupID
    );
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = MemorySpaceCopyToUser(resultOut, &result, sizeof(result));
    if (oserr != OS_EOK) {
        DestroyHandle(result.Handle);
    }
    return oserr;
}

oserr_t
ScGetThreadMemorySpaceHandle(
    _In_  uuid_t  threadHandle,
    _Out_ uuid_t* handleOut)
{
    Thread_t* thread;
    oserr_t   oserr;
    
    if (handleOut == NULL) {
        return OS_EUNKNOWN;
    }

    oserr = CapabilityVerify(CAPABILITY_MEMORYSPACE_MANAGEMENT);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = AcquireGlobalHandle(threadHandle, HandleTypeThread, (void**)&thread);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // A global thread ID exists before its memory space is ready for callers.
    if (ThreadMemorySpace(thread) == NULL) {
        oserr = OS_ENOENT;
    } else {
        *handleOut = ThreadMemorySpaceHandle(thread);
    }
    ReleaseGlobalHandle(threadHandle);
    return oserr;
}

oserr_t
ScCreateMemorySpaceMapping(
    _In_  uuid_t                          handle,
    _In_  struct MemoryMappingParameters* mappingParameters,
    _Out_ void**                          addressOut)
{
    MemorySpace_t* memorySpace = (MemorySpace_t*)LookupHandle(handle, HandleTypeMemorySpace);
    unsigned int   memoryFlags   = MAPPING_COMMIT | MAPPING_USERSPACE;
    unsigned int   copyFlags     = MAPPING_COMMIT | MAPPING_USERSPACE | MAPPING_PERSISTENT;
    vaddr_t        copyPlacement = 0;
    int            pageCount;
    uintptr_t*     pages;
    oserr_t        oserr;
    TRACE("[sc_map] target address 0x%" PRIxIN ", flags 0x%x, length 0x%" PRIxIN,
          mappingParameters->VirtualAddress, mappingParameters->Flags, mappingParameters->Length);

    if (mappingParameters == NULL || addressOut == NULL) {
        return OS_EINVALPARAMS;
    }
    
    if (memorySpace == NULL) {
        return OS_ENOENT;
    }

    oserr = CapabilityVerify(CAPABILITY_MEMORYSPACE_MANAGEMENT);
    if (oserr != OS_EOK) {
        return oserr;
    }

    pageCount = DIVUP(mappingParameters->Length, GetMemorySpacePageSize());
    pages     = kmalloc(sizeof(uintptr_t) * pageCount);
    if (!pages) {
        return OS_EOOM;
    }
    
    if (mappingParameters->Flags & MEMORY_EXECUTABLE) {
        memoryFlags |= MAPPING_EXECUTABLE;
    }
    if (!(mappingParameters->Flags & MEMORY_WRITE)) {
        memoryFlags |= MAPPING_READONLY;
    }

    // Create the original mapping in the memory space passed, with the correct
    // access flags. The copied one must have all kinds of access.
    oserr = MemorySpaceMap(
            memorySpace,
            &(struct MemorySpaceMapOptions) {
                .VirtualStart = mappingParameters->VirtualAddress,
                .Pages = pages,
                .Length = mappingParameters->Length,
                .Mask = __MASK,
                .Flags = memoryFlags,
                .PlacementFlags = MAPPING_VIRTUAL_FIXED
            },
            &mappingParameters->VirtualAddress
    );
    kfree(pages);
    
    if (oserr != OS_EOK) {
        ERROR("ScCreateMemorySpaceMapping::Failed the create mapping in original space");
        return oserr;
    }
    
    // Create a cloned copy in our own memory space, however we will set new placement and
    // access flags
    if (memoryFlags & MAPPING_EXECUTABLE) {
        // The caller writes the code through this copy after the original has
        // become executable. The flag makes the kernel sync the code when the
        // caller removes the copy, which it does when it is done writing.
        copyFlags |= MAPPING_XHWSYNC;
    }
    oserr = MemorySpaceCloneMapping(
            memorySpace,
            GetCurrentMemorySpace(),
            mappingParameters->VirtualAddress,
            &copyPlacement,
            mappingParameters->Length,
            copyFlags,
            MAPPING_VIRTUAL_PROCESS
    );
    if (oserr != OS_EOK) {
        ERROR("ScCreateMemorySpaceMapping::Failed the create mapping in parent space");
        MemorySpaceUnmap(memorySpace, mappingParameters->VirtualAddress, mappingParameters->Length);
    }
    TRACE("[sc_map] local address 0x%" PRIxIN ", flags 0x%x, length 0x%" PRIxIN,
          copyPlacement, copyFlags, mappingParameters->Length);
    *addressOut = (void*)copyPlacement;
    return oserr;
}

oserr_t
ScMapThreadMemoryRegion(
    _In_  uuid_t    threadHandle,
    _In_  uintptr_t stackPointer,
    _Out_ void**    topOfStack,
    _Out_ void**    pointerOut)
{
    Thread_t*  thread;
    uintptr_t  copiedAddress;
    size_t     pageOffset;
    oserr_t    status;

    status = CapabilityVerify(CAPABILITY_MEMORYSPACE_MANAGEMENT);
    if (status != OS_EOK) {
        return status;
    }

    status = AcquireGlobalHandle(threadHandle, HandleTypeThread, (void**)&thread);
    if (status != OS_EOK) {
        return status;
    }
    
    if (ThreadMemorySpace(thread) == NULL) {
        ReleaseGlobalHandle(threadHandle);
        return OS_ENOENT;
    }

    // Map the two pages that start at the page holding the supplied address, so
    // bytes above it can be inspected even when it is near a page boundary.
    // Clone from the page start so the clone does not reach a third page.
    // Keep the thread referenced through the clone.
    pageOffset = stackPointer % GetMemorySpacePageSize();
    status = MemorySpaceCloneMapping(
        ThreadMemorySpace(thread),
        GetCurrentMemorySpace(),
        stackPointer - pageOffset,
        &copiedAddress,
        GetMemorySpacePageSize() * 2,
        MAPPING_COMMIT | MAPPING_USERSPACE | MAPPING_PERSISTENT,
        MAPPING_VIRTUAL_PROCESS
    );
    ReleaseGlobalHandle(threadHandle);
    if (status != OS_EOK) {
        return status;
    }

    *pointerOut = (void*)(copiedAddress + pageOffset);
    *topOfStack = (void*)(copiedAddress + (GetMemorySpacePageSize() * 2));
    return OS_EOK;
}
