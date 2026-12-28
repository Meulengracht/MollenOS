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
        _Out_ vaddr_t*       addressOut)
{
    int        pageCount;
    uintptr_t* pages = NULL;
    oserr_t    oserr;

    // MemorySpaceMap stores the physical pages of a committed mapping here. A
    // reservation has no physical pages yet and does not use the list.
    if (memoryFlags & MAPPING_COMMIT) {
        pageCount = DIVUP(length, GetMemorySpacePageSize());
        pages     = kmalloc(sizeof(uintptr_t) * pageCount);
        if (!pages) {
            WARNING("__PerformAllocation: cannot allocate size 0x%" PRIxIN ", page count %i", length, pageCount);
            return OS_EOOM;
        }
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
            addressOut
    );
    kfree(pages);
    return oserr;
}

/**
 * @brief Removes a mapping that ScMemoryAllocate made but could not report.
 *
 * @param memorySpace Memory space of the caller.
 * @param address Address that would have been reported, or 0.
 * @param length Length that the caller asked for.
 * @param flags MEMORY_* flags that the caller asked for.
 */
static void
__RemoveNewMapping(
        _In_ MemorySpace_t* memorySpace,
        _In_ vaddr_t        address,
        _In_ size_t         length,
        _In_ unsigned int   flags)
{
    size_t  pageSize = GetMemorySpacePageSize();
    oserr_t oserr;

    // A fixed address inside an existing allocation reports no address. The new
    // pages belong to that allocation and are freed with it.
    if (address == 0) {
        return;
    }

    // The address of a stack is its top. Unmap from the lowest usable page. The
    // length of a stack at a fixed address includes its guard page.
    if ((flags & MEMORY_STACK) && !(flags & MEMORY_CLONE)) {
        length = DIVUP(length, pageSize) * pageSize;
        if (flags & MEMORY_FIXED) {
            length -= pageSize;
        }
        address -= length;
    }

    oserr = MemorySpaceUnmap(memorySpace, address, length);
    if (oserr != OS_EOK) {
        ERROR("ScMemoryAllocate: removing the mapping at 0x%" PRIxIN ", 0x%" PRIxIN " bytes failed: %u",
              address, length, oserr);
    }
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
    vaddr_t        fixedAddress;
    vaddr_t        allocatedAddress = 0;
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
        if (!hint) {
            return OS_EINVALPARAMS;
        }

        // The clone maps the source pages into the caller, so all of them must
        // be userspace memory. The call has no argument for the address of a
        // fixed clone. allocatedAddress is 0 then, which the memory space refuses.
        if (!MemorySpaceIsUserRange((uintptr_t)hint, length)) {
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
    } else {
        // A fixed mapping starts at the page that holds the hint. For a stack
        // that page is the guard page, and the length includes it.
        fixedAddress = (vaddr_t)hint & ~(GetMemorySpacePageSize() - 1);
        if ((flags & MEMORY_FIXED) && !MemorySpaceIsUserRange(fixedAddress, length)) {
            return OS_EINVALPARAMS;
        }

        oserr = __PerformAllocation(
                memorySpace,
                hint,
                length,
                memoryFlags,
                placementFlags,
                &allocatedAddress
        );
    }
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = MemorySpaceCopyToUser(memoryOut, &allocatedAddress, sizeof(allocatedAddress));
    if (oserr != OS_EOK) {
        __RemoveNewMapping(memorySpace, allocatedAddress, length, flags);
    }
    TRACE("ScMemoryAllocate returns=0x%" PRIxIN, allocatedAddress);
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

    // The range must be userspace memory. The memory space also clears pages that
    // it has no allocation record for, so kernel addresses are rejected here first.
    if (!MemorySpaceIsUserRange(address, length)) {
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
    OSMemoryDescriptor_t result = { 0 };
    oserr_t              osStatus;

    if (!memoryPointer || !descriptor) {
        return OS_EINVALPARAMS;
    }

    osStatus = MemorySpaceQuery(GetCurrentMemorySpace(), (vaddr_t)memoryPointer, &result);
    if (osStatus != OS_EOK) {
        return osStatus;
    }

    result.Attributes = __ConvertToUserMemoryFlags(result.Attributes);
    return MemorySpaceCopyToUser(descriptor, &result, sizeof(OSMemoryDescriptor_t));
}

// The most pages that ScMemoryQueryAttributes looks up in one step. This bounds
// the kernel copy of the attributes, whatever length the caller asks for.
#define __ATTRIBUTES_PER_PART 64

oserr_t
ScMemoryQueryAttributes(
        _In_ void*         memoryPointer,
        _In_ size_t        length,
        _In_ unsigned int* attributesArray)
{
    MemorySpace_t* memorySpace = GetCurrentMemorySpace();
    unsigned int   part[__ATTRIBUTES_PER_PART];
    size_t         pageSize = GetMemorySpacePageSize();
    size_t         entries = DIVUP(length, pageSize);
    size_t         done = 0;
    size_t         count;
    size_t         i;
    uintptr_t      address = (uintptr_t)memoryPointer;
    oserr_t        osStatus;

    if (!address || !entries || !attributesArray) {
        return OS_EINVALPARAMS;
    }

    // The attributes of kernel pages are not for userspace.
    if (!MemorySpaceIsUserRange(address, length)) {
        return OS_EINVALPARAMS;
    }

    while (done < entries) {
        count = entries - done;
        if (count > __ATTRIBUTES_PER_PART) {
            count = __ATTRIBUTES_PER_PART;
        }

        osStatus = GetMemorySpaceAttributes(
                memorySpace,
                address + done * pageSize,
                count * pageSize,
                &part[0]
        );
        if (osStatus != OS_EOK) {
            // A lookup that stops after the first page of the range is incomplete.
            return (osStatus == OS_ENOENT && done != 0) ? OS_EINCOMPLETE : osStatus;
        }

        for (i = 0; i < count; i++) {
            part[i] = __ConvertToUserMemoryFlags(part[i]);
        }

        osStatus = MemorySpaceCopyToUser(&attributesArray[done], &part[0], count * sizeof(unsigned int));
        if (osStatus != OS_EOK) {
            return osStatus;
        }
        done += count;
    }
    return OS_EOK;
}

oserr_t
ScSHMCreate(
    _In_ SHM_t*       shm,
    _In_ SHMHandle_t* handle)
{
    SHM_t       request;
    SHMHandle_t result;
    oserr_t     status;
    oserr_t     cleanupStatus;

    status = MemorySpaceCopyFromUser(&request, shm, sizeof(SHM_t));
    if (status != OS_EOK) {
        return status;
    }

    status = SHMCreate(&request, &result);
    if (status != OS_EOK) {
        return status;
    }

    status = MemorySpaceCopyToUser(handle, &result, sizeof(SHMHandle_t));
    if (status != OS_EOK) {
        // The caller never learns about the buffer, so release it again.
        cleanupStatus = SHMDetach(&result);
        if (cleanupStatus != OS_EOK) {
            ERROR("ScSHMCreate: SHMDetach id %u failed: %u", result.ID, cleanupStatus);
        }
    }
    return status;
}

// Tells whether the mapping in a handle that was read from the caller lies in
// userspace memory. The caller can write any address and length into its handle.
static bool
__HasUserMapping(
    _In_ const SHMHandle_t* handle)
{
    return handle->Buffer == NULL ||
        MemorySpaceIsUserRange((uintptr_t)handle->Buffer, handle->Length);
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

    if (!__HasUserMapping(&handleCopy)) {
        return OS_EINVALPARAMS;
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
    int     count = 0;
    oserr_t status;

    // With a list, the count tells how many entries the list has room for. Keep
    // a kernel copy, so the caller cannot change it after the list was checked.
    if (sgOut != NULL) {
        status = MemorySpaceCopyFromUser(&count, sgCountOut, sizeof(int));
        if (status != OS_EOK) {
            return status;
        }

        if (count <= 0 || (size_t)count > SIZE_MAX / sizeof(SHMSG_t) ||
            !MemorySpaceIsUserRange((uintptr_t)sgOut, (size_t)count * sizeof(SHMSG_t))) {
            return OS_EINVALPARAMS;
        }
    }

    status = SHMBuildSG(shmID, &count, sgOut);
    if (status != OS_EOK) {
        return status;
    }
    return MemorySpaceCopyToUser(sgCountOut, &count, sizeof(int));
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

    // A new mapping replaces the one in the handle.
    if (!__HasUserMapping(&handleCopy)) {
        return OS_EINVALPARAMS;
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

    if (!MemorySpaceIsUserRange((uintptr_t)address, length)) {
        return OS_EINVALPARAMS;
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

    if (!MemorySpaceIsUserRange((uintptr_t)address, length)) {
        return OS_EINVALPARAMS;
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
    uuid_t    result = UUID_INVALID;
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
        result = ThreadMemorySpaceHandle(thread);
    }
    ReleaseGlobalHandle(threadHandle);
    if (oserr != OS_EOK) {
        return oserr;
    }
    return MemorySpaceCopyToUser(handleOut, &result, sizeof(uuid_t));
}

oserr_t
ScCreateMemorySpaceMapping(
    _In_  uuid_t                          handle,
    _In_  struct MemoryMappingParameters* mappingParameters,
    _Out_ void**                          addressOut)
{
    MemorySpace_t*                 memorySpace = (MemorySpace_t*)LookupHandle(handle, HandleTypeMemorySpace);
    struct MemoryMappingParameters parameters;
    unsigned int                   memoryFlags   = MAPPING_COMMIT | MAPPING_USERSPACE;
    unsigned int                   copyFlags     = MAPPING_COMMIT | MAPPING_USERSPACE | MAPPING_PERSISTENT;
    vaddr_t                        copyPlacement = 0;
    int                            pageCount;
    uintptr_t*                     pages;
    oserr_t                        oserr;
    oserr_t                        status;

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

    oserr = MemorySpaceCopyFromUser(&parameters, mappingParameters, sizeof(struct MemoryMappingParameters));
    if (oserr != OS_EOK) {
        return oserr;
    }
    TRACE("[sc_map] target address 0x%" PRIxIN ", flags 0x%x, length 0x%" PRIxIN,
          parameters.VirtualAddress, parameters.Flags, parameters.Length);

    // The mapping starts at the page that holds the address. The caller picks
    // both, so all of it must be userspace memory.
    if (!MemorySpaceIsUserRange(
            parameters.VirtualAddress & ~(GetMemorySpacePageSize() - 1),
            parameters.Length)) {
        return OS_EINVALPARAMS;
    }

    pageCount = DIVUP(parameters.Length, GetMemorySpacePageSize());
    pages     = kmalloc(sizeof(uintptr_t) * pageCount);
    if (!pages) {
        return OS_EOOM;
    }
    
    if (parameters.Flags & MEMORY_EXECUTABLE) {
        memoryFlags |= MAPPING_EXECUTABLE;
    }
    if (!(parameters.Flags & MEMORY_WRITE)) {
        memoryFlags |= MAPPING_READONLY;
    }

    // Create the original mapping in the memory space passed, with the correct
    // access flags. The copied one must have all kinds of access.
    oserr = MemorySpaceMap(
            memorySpace,
            &(struct MemorySpaceMapOptions) {
                .VirtualStart = parameters.VirtualAddress,
                .Pages = pages,
                .Length = parameters.Length,
                .Mask = __MASK,
                .Flags = memoryFlags,
                .PlacementFlags = MAPPING_VIRTUAL_FIXED
            },
            &parameters.VirtualAddress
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
            parameters.VirtualAddress,
            &copyPlacement,
            parameters.Length,
            copyFlags,
            MAPPING_VIRTUAL_PROCESS
    );
    if (oserr != OS_EOK) {
        ERROR("ScCreateMemorySpaceMapping::Failed the create mapping in parent space");
        MemorySpaceUnmap(memorySpace, parameters.VirtualAddress, parameters.Length);
        return oserr;
    }
    TRACE("[sc_map] local address 0x%" PRIxIN ", flags 0x%x, length 0x%" PRIxIN,
          copyPlacement, copyFlags, parameters.Length);

    oserr = MemorySpaceCopyToUser(
        &mappingParameters->VirtualAddress,
        &parameters.VirtualAddress,
        sizeof(parameters.VirtualAddress)
    );
    if (oserr == OS_EOK) {
        oserr = MemorySpaceCopyToUser(addressOut, &copyPlacement, sizeof(copyPlacement));
    }
    if (oserr == OS_EOK) {
        return OS_EOK;
    }

    // The caller never learns the address of the copy, so remove both mappings.
    // The copy goes first, as it maps the pages that the original owns.
    status = MemorySpaceUnmap(GetCurrentMemorySpace(), copyPlacement, parameters.Length);
    if (status != OS_EOK) {
        ERROR("ScCreateMemorySpaceMapping: removing the copy at 0x%" PRIxIN " failed: %u", copyPlacement, status);
        return oserr;
    }
    status = MemorySpaceUnmap(memorySpace, parameters.VirtualAddress, parameters.Length);
    if (status != OS_EOK) {
        ERROR("ScCreateMemorySpaceMapping: removing the mapping at 0x%" PRIxIN " failed: %u",
              parameters.VirtualAddress, status);
    }
    return oserr;
}

static bool
__HasMemory(
    _In_ MemorySpace_t* memorySpace,
    _In_ vaddr_t        pageAddress)
{
    unsigned int attributes = 0;
    oserr_t      status;

    // An address without a page table is an error on x86 and has no attributes on
    // AArch64. A page that was reserved and never used has attributes, but not
    // MAPPING_COMMIT.
    status = GetMemorySpaceAttributes(memorySpace, pageAddress, GetMemorySpacePageSize(), &attributes);
    return status == OS_EOK && (attributes & MAPPING_COMMIT) != 0;
}

static bool
__IsSameMapping(
    _In_ MemorySpace_t* memorySpace,
    _In_ vaddr_t        firstAddress,
    _In_ vaddr_t        secondAddress)
{
    OSMemoryDescriptor_t first;
    OSMemoryDescriptor_t second;
    oserr_t              firstStatus = MemorySpaceQuery(memorySpace, firstAddress, &first);
    oserr_t              secondStatus = MemorySpaceQuery(memorySpace, secondAddress, &second);

    // The first stack of a thread has no record (OS_ENOENT), and neither has
    // anything else in the thread region.
    if (firstStatus != OS_EOK || secondStatus != OS_EOK) {
        return firstStatus == secondStatus;
    }
    return first.StartAddress == second.StartAddress;
}

// The page above the stack pointer is only handed over when it has memory and belongs
// to the same mapping. When the stack pointer is on the top page of a stack, nothing is
// mapped above it, or something else. A page inside a stack has no memory before its
// first use. The clone refuses the whole range when one page has no memory, and also
// when it reaches into shared memory. Of two mappings it keeps only the first from
// being freed.
static size_t
__GetStackRegionLength(
    _In_ MemorySpace_t* memorySpace,
    _In_ vaddr_t        pageAddress)
{
    size_t  pageSize  = GetMemorySpacePageSize();
    vaddr_t pageAbove = pageAddress + pageSize;

    if (MemorySpaceIsUserRange(pageAbove, pageSize) &&
        __HasMemory(memorySpace, pageAbove) &&
        __IsSameMapping(memorySpace, pageAddress, pageAbove)) {
        return pageSize * 2;
    }
    return pageSize;
}

oserr_t
ScMapThreadMemoryRegion(
    _In_  uuid_t    threadHandle,
    _In_  uintptr_t stackPointer,
    _Out_ void**    topOfStack,
    _Out_ void**    pointerOut)
{
    Thread_t*  thread;
    vaddr_t    copiedAddress = 0;
    vaddr_t    pageAddress;
    size_t     pageOffset;
    size_t     length;
    void*      pointer;
    void*      top;
    oserr_t    status;
    oserr_t    cleanupStatus;

    status = CapabilityVerify(CAPABILITY_MEMORYSPACE_MANAGEMENT);
    if (status != OS_EOK) {
        return status;
    }

    // The clone gives the caller the pages, so they must be userspace memory.
    // The page above is checked in __GetStackRegionLength.
    pageOffset = stackPointer % GetMemorySpacePageSize();
    pageAddress = stackPointer - pageOffset;
    if (!MemorySpaceIsUserRange(pageAddress, GetMemorySpacePageSize())) {
        return OS_EINVALPARAMS;
    }

    status = AcquireGlobalHandle(threadHandle, HandleTypeThread, (void**)&thread);
    if (status != OS_EOK) {
        return status;
    }
    
    if (ThreadMemorySpace(thread) == NULL) {
        ReleaseGlobalHandle(threadHandle);
        return OS_ENOENT;
    }

    if (!__HasMemory(ThreadMemorySpace(thread), pageAddress)) {
        ERROR("ScMapThreadMemoryRegion: thread %u has no memory at its stack pointer 0x%" PRIxIN,
              threadHandle, stackPointer);
        ReleaseGlobalHandle(threadHandle);
        return OS_ENOENT;
    }

    // Map the page that holds the supplied address, and the page above when there
    // is one, so bytes above the address can be inspected even when it is near a
    // page boundary. Clone from the page start so the clone does not reach another
    // page. Keep the thread referenced through the clone.
    length = __GetStackRegionLength(ThreadMemorySpace(thread), pageAddress);
    status = MemorySpaceCloneMapping(
        ThreadMemorySpace(thread),
        GetCurrentMemorySpace(),
        pageAddress,
        &copiedAddress,
        length,
        MAPPING_COMMIT | MAPPING_USERSPACE | MAPPING_PERSISTENT,
        MAPPING_VIRTUAL_PROCESS
    );
    ReleaseGlobalHandle(threadHandle);
    if (status != OS_EOK) {
        ERROR("ScMapThreadMemoryRegion: cloning 0x%" PRIxIN " bytes at 0x%" PRIxIN " of thread %u failed: %u",
              length, pageAddress, threadHandle, status);
        return status;
    }

    pointer = (void*)(copiedAddress + pageOffset);
    top = (void*)(copiedAddress + length);
    status = MemorySpaceCopyToUser(pointerOut, &pointer, sizeof(void*));
    if (status == OS_EOK) {
        status = MemorySpaceCopyToUser(topOfStack, &top, sizeof(void*));
    }
    if (status != OS_EOK) {
        // The caller does not learn both addresses, so remove the clone again.
        cleanupStatus = MemorySpaceUnmap(GetCurrentMemorySpace(), copiedAddress, length);
        if (cleanupStatus != OS_EOK) {
            ERROR("ScMapThreadMemoryRegion: removing the clone at 0x%" PRIxIN " failed: %u",
                  copiedAddress, cleanupStatus);
        }
    }
    return status;
}
