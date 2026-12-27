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

#include <debug.h>

#include "private.h"

vaddr_t
MSMappingAllocate(
    _In_ MemorySpace_t*                memorySpace,
    _In_ struct MemorySpaceMapOptions* options,
    _In_ size_t                        length)
{
    struct MSContext*    context = __MSContextGet(memorySpace);
    struct MSAllocation* allocation;
    vaddr_t              address;
    oserr_t              oserr;

    if (context == NULL) {
        ERROR("MSMappingAllocate: requested process memory for non-process memory space");
        return 0;
    }

    if (options->SHMView != NULL) {
        oserr = AcquireGlobalHandle(options->SHMViewID, HandleTypeSHMView, NULL);
        if (oserr != OS_EOK) {
            return 0;
        }
    }
    address = DynamicMemoryPoolAllocate(&context->Heap, length);
    if (address == 0) {
        ERROR("MSMappingAllocate: cannot allocate 0x%zx bytes of memory", length);
    } else {
        // Tracking kernel allocations would recurse through kmalloc here.
        oserr = MSAllocationCreate(memorySpace, options->SHMTag, address, length, options->Flags);
        if (oserr != OS_EOK) {
            ERROR("MSMappingAllocate: cannot register allocation");
            DynamicMemoryPoolFree(&context->Heap, address);
            address = 0;
        }
    }
    if (options->SHMView != NULL) {
        if (address == 0) {
            ReleaseGlobalHandleChecked(options->SHMViewID, "MSMappingAllocate");
        } else {
            allocation = MSAllocationLookup(context, address);
            allocation->SHM.ReferenceID = options->SHMViewID;
            allocation->SHM.View = options->SHMView;
            allocation->SHM.Offset = options->SHMOffset;
        }
    }
    return address;
}

oserr_t
MSMappingRollback(
    _In_ MemorySpace_t* memorySpace,
    _In_ vaddr_t        address,
    _In_ size_t         length)
{
    struct MSContext*    context = __MSContextGet(memorySpace);
    struct MSAllocation* allocation;

    // The caller must hold UserCopyLock from mapping creation through rollback.
    // The allocation stays valid. No new allocation is needed on the error path.
    allocation = MSAllocationLookup(context, address);
    allocation->SHM.CleanupState = MSRestrictedCleanupPending;
    return MSUnmap(memorySpace, address, length);
}

static struct MSAllocation*
__FindPendingCleanup(
    _In_ struct MSContext* context,
    _In_ uuid_t            viewID)
{
    struct MSAllocation* allocation;
    struct MSAllocation* result = NULL;

    // The caller must hold UserCopyLock until it finishes using the result.
    MutexLock(&context->SyncObject);
    foreach(element, &context->Allocations) {
        allocation = element->value;
        if (allocation->SHM.ReferenceID == viewID &&
            allocation->SHM.CleanupState == MSRestrictedCleanupPending) {
            result = allocation;
            break;
        }
    }
    MutexUnlock(&context->SyncObject);
    return result;
}

oserr_t
MSMappingCleanup(
    _In_ MemorySpace_t* memorySpace,
    _In_ uuid_t         viewID)
{
    struct MSContext*    context = __MSContextGet(memorySpace);
    struct MSAllocation* allocation;
    oserr_t              status = OS_EOK;

    while ((allocation = __FindPendingCleanup(context, viewID)) != NULL) {
        status = MSUnmap(memorySpace, allocation->Address, allocation->Length);
        if (status != OS_EOK) {
            break;
        }
    }
    return status;
}

oserr_t
MSMappingCloneOptions(
    _In_  struct MSAllocation*          allocation,
    _In_  vaddr_t                       address,
    _In_  size_t                        length,
    _In_  unsigned int                  memoryFlags,
    _In_  unsigned int                  placementFlags,
    _Out_ struct MemorySpaceMapOptions* options)
{
    size_t pageSize     = GetMemorySpacePageSize();
    size_t pageOffset = address % pageSize;

    if ((placementFlags & MAPPING_VIRTUAL_MASK) != MAPPING_VIRTUAL_PROCESS) {
        return OS_ENOTSUPPORTED;
    }

    if (length > SIZE_MAX - pageOffset - (pageSize - 1)) {
        return OS_EINVALPARAMS;
    }

    *options = (struct MemorySpaceMapOptions) {
        .SHMTag = SHMViewBufferID(allocation->SHM.View),
        .SHMView = allocation->SHM.View,
        .SHMViewID = allocation->SHM.ReferenceID,
        .SHMOffset = allocation->SHM.Offset + address - pageOffset - allocation->Address,
        .Length = DIVUP(length + pageOffset, pageSize) * pageSize,
        .Mask = __MASK,
        .Flags = MAPPING_USERSPACE | MAPPING_PERSISTENT | MAPPING_COMMIT |
                 (memoryFlags & (MAPPING_READONLY | MAPPING_EXECUTABLE)) |
                 (allocation->Flags & MAPPING_NOCACHE),
        .PlacementFlags = MAPPING_VIRTUAL_PROCESS | MAPPING_PHYSICAL_FIXED
    };

    return SHMViewValidateMapping(
        options->SHMView,
        options->SHMOffset,
        options->Length,
        options->Flags
    );
}

oserr_t
MemorySpaceCleanupSHMView(
    _In_ MemorySpace_t* memorySpace,
    _In_ uuid_t         viewID)
{
    struct MSContext* context;
    oserr_t           status;

    if (memorySpace == NULL) {
        return OS_EINVALPARAMS;
    }

    context = __MSContextGet(memorySpace);
    if (context == NULL) {
        return OS_EOK;
    }

    // Keep each record valid until unmap removes it or leaves it for retry.
    MutexLock(&context->UserCopyLock);
    status = MSMappingCleanup(memorySpace, viewID);
    MutexUnlock(&context->UserCopyLock);
    return status;
}

oserr_t
MemorySpaceMapSHMView(
    _In_  MemorySpace_t*                memorySpace,
    _In_  struct MemorySpaceMapOptions* options,
    _In_  vaddr_t                       previousAddress,
    _In_  size_t                        previousLength,
    _Out_ vaddr_t*                      mappingOut)
{
    struct MSContext* context;
    vaddr_t           address = 0;
    oserr_t           status;
    oserr_t           cleanupStatus;

    if (memorySpace == NULL || options == NULL || options->SHMView == NULL || mappingOut == NULL) {
        return OS_EINVALPARAMS;
    }

    context = __MSContextGet(memorySpace);
    if (context == NULL) {
        return OS_ENOTSUPPORTED;
    }

    // Keep UserCopyLock held across pending cleanup, creating the new mapping,
    // and unmapping the previous mapping or rolling back on failure.
    MutexLock(&context->UserCopyLock);

    status = MSMappingCleanup(memorySpace, options->SHMViewID);
    if (status != OS_EOK) {
        goto exit;
    }

    status = MSMap(memorySpace, options, &address);
    if (status != OS_EOK) {
        goto exit;
    }

    if (previousAddress != 0 || previousLength != 0) {
        status = MSUnmap(memorySpace, previousAddress, previousLength);
        if (status != OS_EOK) {
            cleanupStatus = MSMappingRollback(memorySpace, address, options->Length);
            if (cleanupStatus != OS_EOK) {
                ERROR("MemorySpaceMapSHMView: rollback of 0x%" PRIxPTR " failed: %u",
                      (uintptr_t)address, cleanupStatus);
                status = cleanupStatus;
            }
            goto exit;
        }
    }

    *mappingOut = address;

exit:
    MutexUnlock(&context->UserCopyLock);
    return status;
}

oserr_t
MemorySpaceAcquireSHMViewMapping(
    _In_  MemorySpace_t*           memorySpace,
    _In_  const SHMView_t*         view,
    _In_  vaddr_t                  address,
    _In_  size_t                   length,
    _Out_ MemorySpaceSHMMapping_t* mappingOut)
{
    struct MSContext*    context;
    struct MSAllocation* allocation;
    size_t               offset;
    uuid_t               bufferID;
    oserr_t              status;
    bool                 allowFreedPages;

    if (memorySpace == NULL || view == NULL || mappingOut == NULL || length == 0) {
        return OS_EINVALPARAMS;
    }

    context = __MSContextGet(memorySpace);
    if (context == NULL) {
        return OS_EINVALPARAMS;
    }

    bufferID = SHMViewBufferID(view);
    if (bufferID == UUID_INVALID) {
        return OS_EINVALPARAMS;
    }

    MutexLock(&context->UserCopyLock);
    allowFreedPages = false;
    status = MSAllocationFindSHM(
        context,
        address,
        length,
        allowFreedPages,
        &allocation
    );
    if (status != OS_EOK) {
        MutexUnlock(&context->UserCopyLock);
        return status;
    }
    if (allocation == NULL) {
        MutexUnlock(&context->UserCopyLock);
        return OS_EINVALPARAMS;
    }

    if (SHMViewBufferID(allocation->SHM.View) != bufferID) {
        MutexUnlock(&context->UserCopyLock);
        return OS_EPERMISSIONS;
    }

    offset = allocation->SHM.Offset + address - allocation->Address;
    status = SHMViewValidateMapping(view, offset, length, allocation->Flags);
    if (status != OS_EOK) {
        MutexUnlock(&context->UserCopyLock);
        return status;
    }

    // Prevent unmap while allocation of physical pages may release VM locks.
    allocation = MSAllocationAcquire(context, address);
    MutexUnlock(&context->UserCopyLock);

    if (allocation == NULL) {
        return OS_ENOENT;
    }

    mappingOut->Allocation = allocation;
    mappingOut->Offset = offset;
    return OS_EOK;
}

void
MemorySpaceReleaseSHMMapping(
    _In_        MemorySpace_t*           memorySpace,
    _InOut_Opt_ MemorySpaceSHMMapping_t* mapping)
{
    struct MSContext* context;
    oserr_t           status;

    if (memorySpace == NULL || mapping == NULL || mapping->Allocation == NULL) {
        return;
    }

    context = __MSContextGet(memorySpace);
    if (context == NULL) {
        ERROR("MemorySpaceReleaseSHMMapping: missing context for memory space");
        return;
    }

    status = MSAllocationRelease(context, mapping->Allocation);
    if (status != OS_EOK) {
        ERROR("MemorySpaceReleaseSHMMapping: MSAllocationRelease failed: %u", status);
    }
    mapping->Allocation = NULL;
    mapping->Offset = 0;
}

oserr_t
MemorySpaceAcquireSHMView(
    _In_  MemorySpace_t* memorySpace,
    _In_  vaddr_t        address,
    _In_  size_t         length,
    _Out_ uuid_t*        viewIDOut,
    _Out_ SHMView_t**    viewOut)
{
    struct MSContext*    context;
    struct MSAllocation* allocation;
    SHMView_t*           view = NULL;
    uuid_t               referenceID = UUID_INVALID;
    oserr_t              status;
    bool                 allowFreedPages;

    if (memorySpace == NULL || viewIDOut == NULL || viewOut == NULL) {
        return OS_EINVALPARAMS;
    }

    *viewIDOut = UUID_INVALID;
    *viewOut = NULL;

    context = __MSContextGet(memorySpace);
    if (context == NULL) {
        return OS_EOK;
    }

    MutexLock(&context->UserCopyLock);
    allowFreedPages = false;
    status = MSAllocationFindSHM(
        context,
        address,
        length,
        allowFreedPages,
        &allocation
    );
    if (status != OS_EOK) {
        MutexUnlock(&context->UserCopyLock);
        return status;
    }

    if (allocation != NULL) {
        referenceID = allocation->SHM.ReferenceID;
        status = AcquireGlobalHandle(referenceID, HandleTypeSHMView, (void**)&view);
        if (status != OS_EOK) {
            MutexUnlock(&context->UserCopyLock);
            return status;
        }
    }
    MutexUnlock(&context->UserCopyLock);

    *viewIDOut = referenceID;
    *viewOut = view;
    return OS_EOK;
}
