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
#include <handles/grants.h>
#include <heap.h>
#include <machine.h>
#include <memoryspace.h>
#include <mutex.h>

#include "private.h"

static void
__CleanupMemoryAllocation(
    _In_ element_t* element,
    _In_ void*      context)
{
    struct MSAllocation* allocation = element->value;
    struct MSContext*    msContext = context;
    oserr_t              status;

    // A clone gives its source reference back when its context goes away.
    // The page tables of the group are already gone, so the clone no longer
    // maps the pages. A source in this same context goes away with it, and
    // this context cannot be acquired any more, so it is skipped.
    if (allocation->CloneSource.ContextID != UUID_INVALID &&
        allocation->CloneSource.ContextID != msContext->Security.GlobalHandleID) {
        status = MSCloneSourceRelease(&allocation->CloneSource);
        if (status != OS_EOK) {
            ERROR("__CleanupMemoryAllocation: MSCloneSourceRelease context %u, address 0x%" PRIxIN " failed: %u",
                  allocation->CloneSource.ContextID, allocation->CloneSource.Address, status);
        }
    }

    DynamicMemoryPoolFree(&msContext->Heap, allocation->Address);
    if (allocation->SHM.View != NULL) {
        ReleaseGlobalHandle(allocation->SHM.ReferenceID);
    }
    kfree(allocation->Pages.data);
    kfree(allocation);
}

static void
__MSContextDelete(
    _In_ void* resource)
{
    struct MSContext* context = resource;

    DestroyHandleGrantsTable(context->Security.HandleTable);
    MutexDestruct(&context->SyncObject);
    MutexDestruct(&context->UserCopyLock);
    list_clear(&context->Allocations, __CleanupMemoryAllocation, context);
    DynamicMemoryPoolDestroy(&context->Heap);
    kfree(context);
}

uuid_t
MSContextNew(void)
{
    struct MSContext* context;
    uuid_t            groupGlobalHandleID;

    context = kmalloc(sizeof(struct MSContext));
    if (!context) {
        return UUID_INVALID;
    }

    MutexConstruct(&context->SyncObject, MUTEX_FLAG_PLAIN);
    MutexConstruct(&context->UserCopyLock, MUTEX_FLAG_PLAIN);
    DynamicMemoryPoolConstruct(
        &context->Heap,
        GetMachine()->MemoryMap.UserHeap.Start,
        GetMachine()->MemoryMap.UserHeap.Length,
        GetMachine()->MemoryGranularity
    );
    list_construct(&context->Allocations);
    context->SignalHandler = 0;
    context->Security.GlobalHandleID = UUID_INVALID;
    context->Security.Capabilities = 0;
    context->Security.HandleTable = CreateHandleGrantsTable();
    if (context->Security.HandleTable == NULL) {
        __MSContextDelete(context);
        return UUID_INVALID;
    }

    // Handle services can look up a group by its global ID when they validate
    // a reference. So the grant table must be set up before the ID is published,
    // otherwise a lookup that races with the group creation could see a half
    // initialized security context.
    groupGlobalHandleID = CreateGlobalHandle(HandleTypeMSContext, __MSContextDelete, context);
    if (groupGlobalHandleID == UUID_INVALID) {
        __MSContextDelete(context);
        return UUID_INVALID;
    }
    context->Security.GlobalHandleID = groupGlobalHandleID;
    return groupGlobalHandleID;
}

void
MSContextAddAllocation(
    _In_ struct MSContext*    context,
    _In_ struct MSAllocation* allocation)
{
    MutexLock(&context->SyncObject);
    list_append(&context->Allocations, &allocation->Header);
    MutexUnlock(&context->SyncObject);
}

MSContextSecurity_t*
MemorySpaceGetSecurityContext(void)
{
    MemorySpace_t*    memorySpace = GetCurrentMemorySpace();
    struct MSContext* context;

    if (!memorySpace) {
        return NULL;
    }

    context = __MSContextGet(memorySpace);
    return context != NULL ? &context->Security : NULL;
}

oserr_t
MSContextAcquireSecurity(
    _In_  uint64_t              groupID,
    _Out_ MSContextSecurity_t** securityOut)
{
    struct MSContext* context;
    oserr_t           status;

    // Reject group IDs that do not fit in a handle ID. Otherwise a truncated
    // value could match another valid group.
    if (groupID == 0 || groupID > UINT32_MAX || (uuid_t)groupID == UUID_INVALID) {
        return OS_EINVALPARAMS;
    }

    status = AcquireGlobalHandle((uuid_t)groupID, HandleTypeMSContext, (void**)&context);
    if (status == OS_EOK) {
        *securityOut = &context->Security;
    }
    return status;
}
