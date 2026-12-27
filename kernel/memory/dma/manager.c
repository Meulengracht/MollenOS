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
 * Singleton DMA manager handle lifecycle. Handles creating, publishing,
 * referencing, closing, cancelling, and detaching the manager from the global
 * registry. Attachment registration lives in attachment.c.
 */

#include <assert.h>
#include <debug.h>
#include <handles/global.h>
#include <handles/handle.h>
#include <heap.h>
#include <memoryspace.h>
#include <string.h>

#include "manager_internal.h"
#include "recovery_internal.h"

static Mutex_t       g_managerRegistryLock = OS_MUTEX_INIT(MUTEX_FLAG_PLAIN);
static DMAManager_t* g_manager;

void
DMAManagerDetachClosed(
    _In_ DMAManager_t* manager)
{
    bool releaseRegistryReference = false;

    // Call with both UpdateLock and manager->Lock unlocked. Both handle close and
    // failed creation can reach here, so clear g_manager under the locks to
    // make sure only one path drops the global registry reference. The
    // reference is only dropped once the manager is closed and has no
    // attachments and no domains left.
    MutexLock(&g_managerRegistryLock);
    MutexLock(&manager->Lock);
    if (g_manager == manager && manager->State == DMAManagerClosed &&
        manager->Registry.Count == 0 && manager->DomainCount == 0) {
        g_manager = NULL;
        releaseRegistryReference = true;
    }
    MutexUnlock(&manager->Lock);
    MutexUnlock(&g_managerRegistryLock);

    if (releaseRegistryReference) {
        TRACE("DMAManagerDetachClosed: manager %u dropped from the global registry", manager->ID);
        ReleaseGlobalHandleChecked(manager->ID, __func__);
    }
}

// Hold manager->Lock. Block all recovery groups whenever the manager closes.
// Handle close callbacks use this lock too and must not wait for UpdateLock.
static void
__CloseManagerLocked(
    _In_ DMAManager_t* manager)
{
    manager->State = DMAManagerClosed;

    foreach (node, &manager->Registry.Groups) {
        DMARecoveryBlockLocked(manager, node->value);
    }
}

// Once the manager closes, its group list can no longer change. The registry
// reference keeps the manager and all groups alive while cancelling outside Lock.
static void
__CancelClosedManager(
    _In_ DMAManager_t* manager)
{
    DMARecoveryGroup_t* groups[DMA_MANAGER_MAX_ATTACHMENTS];
    uint32_t            count = 0;

    MutexLock(&manager->Lock);
    assert(manager->State == DMAManagerClosed);
    foreach (node, &manager->Registry.Groups) {
        groups[count++] = node->value;
    }
    MutexUnlock(&manager->Lock);

    for (uint32_t i = 0; i < count; i++) {
        DMARecoveryCancel(groups[i]);
    }
}

static void
__CloseManager(
    _In_ void* resource)
{
    DMAManager_t* manager = resource;

    TRACE("__CloseManager: closing manager %u", manager->ID);

    // Run without UpdateLock so a registration stalled on copying to user space
    // cannot block handle cleanup. Any attachments still registered keep the
    // global registry reference alive until reboot. Registered domains do too.
    MutexLock(&manager->Lock);
    __CloseManagerLocked(manager);
    MutexUnlock(&manager->Lock);
    __CancelClosedManager(manager);
    DMAManagerDetachClosed(manager);
}

static void
__DeleteManager(
    _In_ void* resource)
{
    DMAManager_t* manager = resource;

    // The global registry holds a manager reference while any attachment or
    // domain exists. Both must be gone by the time the manager is deleted.
    assert(manager->State == DMAManagerClosed);
    assert(manager->Registry.Count == 0);
    assert(manager->DomainCount == 0 && manager->Domains.count == 0);
    assert(manager->Registry.Groups.count == 0);
    assert(manager->PendingEvents.count == 0);
    MutexDestruct(&manager->UpdateLock);
    MutexDestruct(&manager->Lock);
    kfree(manager);
}

oserr_t
DMAManagerCheckStateLocked(
    _In_ const DMAManager_t* manager)
{
    if (manager->State == DMAManagerPreparing) {
        return OS_EBUSY;
    }
    if (manager->State == DMAManagerClosed) {
        return OS_ECANCELLED;
    }
    return OS_EOK;
}

// Allocate a manager in the Preparing state, with empty lists and ID counters
// that start at 1. Nothing is registered and no handle exists yet. Returns NULL
// if the allocation fails.
static DMAManager_t*
__AllocateManager(
    _In_ const MSContextSecurity_t* serviceContext)
{
    DMAManager_t* manager;

    manager = kmalloc(sizeof(DMAManager_t));
    if (manager == NULL) {
        return NULL;
    }

    memset(manager, 0, sizeof(DMAManager_t));
    manager->ID = UUID_INVALID;
    manager->OwnerSecurityID = (uint64_t)serviceContext->GlobalHandleID;
    manager->State = DMAManagerPreparing;
    manager->Registry.NextAttachmentID = 1;
    manager->Registry.NextRecoveryGroupID = 1;
    manager->Registry.NextBindingGeneration = 1;
    manager->NextDomainID = 1;
    list_construct(&manager->Registry.Attachments);
    list_construct(&manager->Registry.Groups);
    list_construct(&manager->PendingEvents);
    list_construct(&manager->Domains);

    // Start at 0 so the first check skips scanning when
    // no IOMMU unit has failed.
    atomic_init(&manager->CheckedFailureSequence, 0);
    MutexConstruct(&manager->Lock, MUTEX_FLAG_PLAIN);
    MutexConstruct(&manager->UpdateLock, MUTEX_FLAG_PLAIN);
    return manager;
}

oserr_t
DMAManagerPrepareCreate(
    _Out_ DMAManager_t** managerOut,
    _Out_ uuid_t*        handleOut)
{
    MSContextSecurity_t* serviceContext;
    DMAManager_t*        manager;
    uuid_t               handle;
    oserr_t              status;
    bool                 hasOperationReference = false;

    serviceContext = MemorySpaceGetSecurityContext();
    if (serviceContext == NULL) {
        WARNING("DMAManagerPrepareCreate: manager create denied, the caller has no security context");
        return OS_EPERMISSIONS;
    }

    manager = __AllocateManager(serviceContext);
    if (manager == NULL) {
        ERROR("DMAManagerPrepareCreate: failed to allocate a manager for security group %u",
              serviceContext->GlobalHandleID);
        return OS_EOOM;
    }

    MutexLock(&g_managerRegistryLock);
    if (g_manager != NULL) {
        WARNING("DMAManagerPrepareCreate: manager create refused, manager %u already exists", g_manager->ID);
        MutexUnlock(&g_managerRegistryLock);
        manager->State = DMAManagerClosed;
        __DeleteManager(manager);
        return OS_EBUSY;
    }

    // The caller could guess the handle ID and close it right after CreateHandle
    // installs it. Hold manager->Lock until the ID and references are set so
    // the close callback cannot run mid-setup.
    MutexLock(&manager->Lock);
    handle = CreateHandle(HandleTypeDMAManager, __CloseManager, __DeleteManager, manager);
    if (handle == UUID_INVALID) {
        ERROR("DMAManagerPrepareCreate: failed to create a handle for the manager of security group %u",
              serviceContext->GlobalHandleID);
        MutexUnlock(&manager->Lock);
        MutexUnlock(&g_managerRegistryLock);
        manager->State = DMAManagerClosed;
        __DeleteManager(manager);
        return OS_EOOM;
    }

    manager->ID = handle;

    status = AcquireGlobalHandle(handle, HandleTypeDMAManager, NULL);
    if (status != OS_EOK) {
        ERROR("DMAManagerPrepareCreate: AcquireGlobalHandle operation reference for manager %u failed: %u",
              handle, status);
        goto error;
    }
    hasOperationReference = true;

    status = AcquireGlobalHandle(handle, HandleTypeDMAManager, NULL);
    if (status != OS_EOK) {
        ERROR("DMAManagerPrepareCreate: AcquireGlobalHandle registry reference for manager %u failed: %u",
              handle, status);
        goto error;
    }
    g_manager = manager;
    MutexUnlock(&manager->Lock);
    MutexUnlock(&g_managerRegistryLock);

    TRACE("DMAManagerPrepareCreate: manager %u created, waiting to be published", handle);
    *managerOut = manager;
    *handleOut = handle;
    return OS_EOK;

error:
    manager->State = DMAManagerClosed;
    MutexUnlock(&manager->Lock);
    MutexUnlock(&g_managerRegistryLock);

    // The manager was never added to the global registry. Clean up via the saved
    // handle ID because handle cleanup can schedule deletion before this returns.
    DestroyHandleUnpublishedChecked(handle, __func__);

    if (hasOperationReference) {
        ReleaseGlobalHandleChecked(handle, __func__);
    }
    return status;
}

oserr_t
DMAManagerPublish(
    _In_ DMAManager_t* manager)
{
    MSContextSecurity_t* serviceContext;
    oserr_t              status;

    // Take a temporary reference to the service's security group to make sure
    // it is not shutting down, then drop it so the manager does not keep the
    // security group alive.
    status = MSContextAcquireSecurity(manager->OwnerSecurityID, &serviceContext);
    if (status != OS_EOK) {
        ERROR("DMAManagerPublish: MSContextAcquireSecurity for manager %u failed: %u",
              manager->ID, status);
        MutexLock(&manager->Lock);
        __CloseManagerLocked(manager);
        MutexUnlock(&manager->Lock);
        __CancelClosedManager(manager);
        return OS_ECANCELLED;
    }

    MutexLock(&manager->Lock);
    if (manager->State == DMAManagerPreparing) {
        manager->State = DMAManagerLive;
        status = OS_EOK;
    } else {
        ERROR("DMAManagerPublish: manager %u is no longer preparing", manager->ID);
        status = OS_ECANCELLED;
    }
    MutexUnlock(&manager->Lock);
    if (status == OS_EOK) {
        TRACE("DMAManagerPublish: manager %u is live", manager->ID);
    }

    ReleaseGlobalHandleChecked(
        serviceContext->GlobalHandleID,
        __func__
    );
    return status;
}

void
DMAManagerCancelCreate(
    _In_ DMAManager_t* manager)
{
    __CloseManager(manager);
    DestroyHandleUnpublishedChecked(manager->ID, __func__);
}

oserr_t
DMAManagerReference(
    _In_  uuid_t         handle,
    _Out_ DMAManager_t** managerOut)
{
    MSContextSecurity_t* caller;
    MSContextSecurity_t* serviceContext;
    DMAManager_t*        manager;
    oserr_t              status;

    caller = MemorySpaceGetSecurityContext();
    if (caller == NULL) {
        WARNING("DMAManagerReference: manager %u reference denied, the caller has no security context", handle);
        return OS_EPERMISSIONS;
    }

    status = AcquireHandleReference(handle, HandleTypeDMAManager, (void**)&manager);
    if (status != OS_EOK) {
        WARNING("DMAManagerReference: AcquireHandleReference for manager %u failed: %u", handle, status);
        return status;
    }

    if (manager->OwnerSecurityID != (uint64_t)caller->GlobalHandleID) {
        WARNING("DMAManagerReference: manager %u reference denied, security group %u is not the owner",
                handle, caller->GlobalHandleID);
        DMAManagerRelease(&manager);
        return OS_EPERMISSIONS;
    }

    status = MSContextAcquireSecurity(manager->OwnerSecurityID, &serviceContext);
    if (status != OS_EOK) {
        ERROR("DMAManagerReference: MSContextAcquireSecurity for manager %u failed: %u", handle, status);
        MutexLock(&manager->Lock);
        __CloseManagerLocked(manager);
        MutexUnlock(&manager->Lock);
        __CancelClosedManager(manager);
        DMAManagerRelease(&manager);
        return OS_ECANCELLED;
    }

    MutexLock(&manager->Lock);
    status = DMAManagerCheckStateLocked(manager);
    MutexUnlock(&manager->Lock);
    if (status != OS_EOK) {
        WARNING("DMAManagerReference: manager %u is not accepting requests: %u", handle, status);
        ReleaseGlobalHandleChecked(serviceContext->GlobalHandleID, __func__);
        DMAManagerRelease(&manager);
        return status;
    }
    ReleaseGlobalHandleChecked(serviceContext->GlobalHandleID, __func__);

    *managerOut = manager;
    return OS_EOK;
}

DMAManager_t*
DMAManagerReferenceCurrent(void)
{
    DMAManager_t*        manager;
    enum DMAManagerState state;
    oserr_t              status;

    // While g_manager points at a manager, the registry holds a handle
    // reference on it, and DMAManagerDetachClosed only drops that reference
    // after it cleared g_manager under this lock. Taking the new reference
    // under the same lock therefore cannot race with the manager being freed.
    // The lock order is the one DMAManagerDetachClosed uses: the registry
    // lock, then manager->Lock.
    MutexLock(&g_managerRegistryLock);
    manager = g_manager;
    if (manager == NULL) {
        MutexUnlock(&g_managerRegistryLock);
        return NULL;
    }

    MutexLock(&manager->Lock);
    state = manager->State;
    MutexUnlock(&manager->Lock);
    if (state != DMAManagerLive) {
        MutexUnlock(&g_managerRegistryLock);
        return NULL;
    }

    status = AcquireGlobalHandle(manager->ID, HandleTypeDMAManager, NULL);
    MutexUnlock(&g_managerRegistryLock);
    if (status != OS_EOK) {
        ERROR("DMAManagerReferenceCurrent: AcquireGlobalHandle for manager %u failed: %u",
              manager->ID, status);
        return NULL;
    }
    return manager;
}

void
DMAManagerRelease(
    _InOut_ DMAManager_t** manager)
{
    DMAManager_t* released = *manager;
    uuid_t        handle;

    if (released == NULL) {
        return;
    }

    *manager = NULL;

    handle = released->ID;
    DMAManagerDetachClosed(released);
    ReleaseGlobalHandleChecked(handle, __func__);
}
