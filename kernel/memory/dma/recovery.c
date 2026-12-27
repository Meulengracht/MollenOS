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
 * DMA recovery and hardware stop handling. Blocks recovery groups when a
 * binding closes, an IOMMU unit fails, or a service asks to stop a device.
 * Drains running system calls, revokes bound contexts, and cleans up
 * device resources once the hardware is confirmed stopped.
 */

#include <assert.h>
#include <debug.h>
#include <limits.h>

#include "domain_internal.h"
#include "recovery_internal.h"

/**
 * @brief Temporary reference to a bound context and its callback table.
 *
 * Collected while holding manager->Lock and group->Lock, then invoked and
 * released outside all DMA locks.
 */
typedef struct __DMARecoveryContextRef {
    void*                         Pointer;
    const DMABindingContextOps_t* Ops;
} __DMARecoveryContextRef_t;

// Hold manager->Lock and group->Lock. Queues the same event for every
// attachment in the group, using the group's current stop round (Round).
static void
__QueueGroupEventLocked(
    _In_ DMAManager_t*       manager,
    _In_ DMARecoveryGroup_t* group,
    _In_ uint32_t            reasons)
{
    foreach (node, &manager->Registry.Attachments) {
        DMAAttachment_t* attachment = node->value;

        if (attachment->RecoveryGroup == group) {
            DMAAttachmentQueueEventLocked(
                manager,
                attachment,
                attachment->Binding.Generation,
                group->Stop.Round,
                reasons
            );
        }
    }
}

// Hold access->Lock. Uses relaxed atomic stores so readers outside the lock
// never observe a torn count while the spinlock serializes updates.
oserr_t
DMARecoveryAddOperationLocked(
    _In_ DMARecoveryOperationState_t* access)
{
    unsigned int operations = atomic_load_explicit(&access->Operations, memory_order_relaxed);

    if (operations == UINT_MAX) {
        return OS_EOVERFLOW;
    }
    atomic_store_explicit(&access->Operations, operations + 1, memory_order_relaxed);
    return OS_EOK;
}

// Hold access->Lock. Decrements the active operation count, which must be nonzero.
void
DMARecoveryRemoveOperationLocked(
    _In_ DMARecoveryOperationState_t* access)
{
    unsigned int operations = atomic_load_explicit(&access->Operations, memory_order_relaxed);

    assert(operations != 0);
    atomic_store_explicit(&access->Operations, operations - 1, memory_order_relaxed);
}

// Hold group->Lock. Records that the manager closed, then moves a Live group to
// Blocked. Returns true only if this call blocked the group.
static bool
__MarkGroupBlockedLocked(
    _In_ DMAManager_t*       manager,
    _In_ DMARecoveryGroup_t* group)
{
    bool blocked = false;

    SpinlockAcquireIrq(&group->Access.Lock);
    if (manager->State == DMAManagerClosed) {
        // Record that the manager closed even if recovery is already under way.
        // A stop pass that is allowed to run can still finish, but a driver
        // cannot retry cleanup later.
        atomic_store(&group->Access.ManagerState, DMARecoveryManagerClosed);
    }

    if (group->Access.State == DMARecoveryLive) {
        group->Access.State = DMARecoveryBlocked;
        blocked = true;
    }
    SpinlockReleaseIrq(&group->Access.Lock);
    return blocked;
}

// Hold manager->Lock and group->Lock. Closes the binding of every attachment in
// the group and queues a stop required event for it.
static void
__CloseGroupBindingsLocked(
    _In_ DMAManager_t*       manager,
    _In_ DMARecoveryGroup_t* group)
{
    foreach (node, &manager->Registry.Attachments) {
        DMAAttachment_t* attachment = node->value;

        if (attachment->RecoveryGroup != group) {
            continue;
        }

        if (attachment->Binding.Current != NULL) {
            attachment->Binding.Current->State = DMABindingClosed;
        }

        DMAAttachmentQueueEventLocked(
            manager,
            attachment,
            attachment->Binding.Generation,
            group->Stop.Round,
            DMA_ATTACHMENT_STOP_REQUIRED
        );
    }
}

void
DMARecoveryBlockLocked(
    _In_ DMAManager_t*       manager,
    _In_ DMARecoveryGroup_t* group)
{
    MutexLock(&group->Lock);
    if (!__MarkGroupBlockedLocked(manager, group)) {
        MutexUnlock(&group->Lock);
        return;
    }

    // The stop round (Round) was reserved before operations could start, so
    // blocking never needs memory or new IDs, and a second close cannot undo a
    // confirmed stop.
    group->Stop.CancellationError = OS_EBUSY;
    TRACE("DMARecoveryBlockLocked: recovery group %llu blocked, stop round %llu",
          (unsigned long long)group->ID, (unsigned long long)group->Stop.Round);

    __CloseGroupBindingsLocked(manager, group);
    MutexUnlock(&group->Lock);
}

// Hold manager->Lock and group->Lock. Taking a reference on each context keeps
// it alive after dropping the locks. If a context's reference count already hit
// zero, it is already detaching with no mappings left and must not be reused.
static oserr_t
__CollectContextsLocked(
    _In_  DMARecoveryGroup_t*        group,
    _Out_ __DMARecoveryContextRef_t* contexts,
    _Out_ uint32_t*                  countOut)
{
    oserr_t firstError = OS_EOK;

    *countOut = 0;

    foreach (node, &group->Manager->Registry.Attachments) {
        DMAAttachment_t*              attachment = node->value;
        DMABinding_t*                 binding = attachment->Binding.Current;
        const DMABindingContextOps_t* ops;
        oserr_t                       status;

        if (attachment->RecoveryGroup != group || binding == NULL || binding->Context.Pointer == NULL) {
            continue;
        }

        ops = binding->Context.Ops;
        assert(ops != NULL && ops->Acquire != NULL);
        status = ops->Acquire(binding->Context.Pointer);
        if (status == OS_EOK) {
            contexts[*countOut].Pointer = binding->Context.Pointer;
            contexts[*countOut].Ops = ops;
            (*countOut)++;
        } else if (status != OS_ECANCELLED) {
            ERROR("__CollectContextsLocked: context Acquire group %llu, context %p failed: %u",
                  (unsigned long long)group->ID, binding->Context.Pointer, status);
            if (firstError == OS_EOK) {
                firstError = status;
            }
        }
    }
    return firstError;
}

void
DMARecoveryCancel(
    _In_ DMARecoveryGroup_t* group)
{
    DMAManager_t*             manager = group->Manager;
    __DMARecoveryContextRef_t contexts[DMA_MANAGER_MAX_ATTACHMENTS];
    uint32_t                  count;
    oserr_t                   firstError;
    bool                      notifyManager;

    MutexLock(&manager->Lock);
    MutexLock(&group->Lock);
    if (group->Access.State != DMARecoveryBlocked) {
        MutexUnlock(&group->Lock);
        MutexUnlock(&manager->Lock);
        return;
    }

    if (group->Stop.Phase != DMARecoveryStopIdle) {
        // A cancel pass already in progress may have skipped a releasing mapping
        // or missed one linking in. Request another pass before returning to Idle.
        group->Stop.Phase = DMARecoveryStopCancelAgain;
        MutexUnlock(&group->Lock);
        MutexUnlock(&manager->Lock);
        return;
    }

    do {
        group->Stop.Phase = DMARecoveryStopCancelling;
        firstError = __CollectContextsLocked(group, contexts, &count);
        if (firstError != OS_EOK) {
            ERROR("DMARecoveryCancel: __CollectContextsLocked group %llu failed: %u",
                  (unsigned long long)group->ID, firstError);
        }
        MutexUnlock(&group->Lock);
        MutexUnlock(&manager->Lock);

        for (uint32_t i = 0; i < count; i++) {
            oserr_t status = contexts[i].Ops->Revoke(contexts[i].Pointer);

            if (status != OS_EOK) {
                ERROR("DMARecoveryCancel: context Revoke group %llu, context %p failed: %u",
                      (unsigned long long)group->ID, contexts[i].Pointer, status);
                if (firstError == OS_EOK) {
                    firstError = status;
                }
            }
            contexts[i].Ops->Release(contexts[i].Pointer);
        }

        MutexLock(&manager->Lock);
        MutexLock(&group->Lock);
        group->Stop.CancellationError = firstError;
        // Keep cancellation active across retries. CompleteStop must wait for a pass
        // that saw every cancel request made before taking the lock.
    } while (group->Stop.Phase == DMARecoveryStopCancelAgain);

    group->Stop.Phase = DMARecoveryStopIdle;
    notifyManager = manager->State == DMAManagerLive;

    MutexUnlock(&group->Lock);
    MutexUnlock(&manager->Lock);
    if (notifyManager) {
        // If signaling watchers fails, the events stay queued for polling.
        DMAManagerNotifyEvents(manager, __func__);
    }
}

// Hold group->Lock. A blocked group needs a cancel pass while a pass is still
// running, or when the last pass failed or never ran. Blocking sets the
// cancellation error to OS_EBUSY, so a group that was just blocked always
// needs one. A blocked group whose last pass finished without error does not,
// and neither does a group whose stop has already been confirmed.
static bool
__CancelPassNeededLocked(
    _In_ DMARecoveryGroup_t* group)
{
    return group->Access.State == DMARecoveryBlocked &&
        (group->Stop.Phase != DMARecoveryStopIdle || group->Stop.CancellationError != OS_EOK);
}

// Hold manager->Lock. A unit failed. Blocks the recovery group of every
// attached device on that unit. Each group that still needs a cancel pass is
// added to groups, unless it is already in the list. This covers all
// attachments and not only the ones in the domain that reported the failure.
// The unit may fail between the health checks of two domains in the caller's
// loop, so going through all attachments here avoids missing one.
//
// A failed unit stays failed, and its attachments stay until deviced has
// stopped the hosts. Every later pass finds the same groups again. A group
// that an earlier pass already handled is left out. Cancelling it again finds
// nothing new, and the end of that cancel pass would wake deviced. Its next
// event read would run this pass again, and so on without end.
static void
__BlockGroupsOfUnitLocked(
    _In_    DMAManager_t*        manager,
    _In_    DMAIOMMUUnit_t*      unit,
    _InOut_ DMARecoveryGroup_t** groups,
    _InOut_ uint32_t*            count)
{
    foreach (member, &manager->Registry.Attachments) {
        DMAAttachment_t*    attachment = member->value;
        DMARecoveryGroup_t* group;
        uint32_t            index;
        bool                cancelNeeded;

        if (attachment->Domain == NULL || attachment->Domain->Unit != unit) {
            continue;
        }

        // Skip a group that is already in the list.
        group = attachment->RecoveryGroup;
        for (index = 0; index < *count && groups[index] != group; index++) {
        }
        if (index != *count) {
            continue;
        }

        assert(*count < DMA_MANAGER_MAX_ATTACHMENTS);
        DMARecoveryBlockLocked(manager, group);

        MutexLock(&group->Lock);
        cancelNeeded = __CancelPassNeededLocked(group);
        MutexUnlock(&group->Lock);
        if (cancelNeeded) {
            groups[(*count)++] = group;
        }
    }
}

// Cancel the waiting work of a blocked group, then report whether the group is
// done. A blocked group is only done when no cancel pass is running and the
// last pass found no error. Otherwise the result says why it is not done.
static oserr_t
__CancelBlockedGroup(
    _In_ DMARecoveryGroup_t* group)
{
    oserr_t status = OS_EOK;

    DMARecoveryCancel(group);

    MutexLock(&group->Lock);
    if (group->Access.State == DMARecoveryBlocked) {
        status = group->Stop.Phase == DMARecoveryStopIdle ? group->Stop.CancellationError : OS_EBUSY;
    }
    MutexUnlock(&group->Lock);
    return status;
}

// Fast check for IOMMU failures. Compares the manager's last checked sequence
// against the global failure counter, skipping the domain walk when nothing
// changed (unless the counter saturated at UINT_MAX).
oserr_t
DMARecoveryCheckFailures(
    _In_ DMAManager_t* manager)
{
    unsigned int sequence = DMAIOMMUGetFailureSequence();

    if (sequence != UINT_MAX && atomic_load(&manager->CheckedFailureSequence) == sequence) {
        return OS_EOK;
    }
    return DMARecoveryBlockFailedUnits(manager);
}

// Hold manager->Lock. Takes a reference on each group in the list, because the
// group pointers are only safe while the lock is held. A group that cannot be
// referenced is set to NULL and skipped by the caller. Returns the first
// reference error, or OS_EOK.
static oserr_t
__AcquireGroupReferencesLocked(
    _In_ DMARecoveryGroup_t** groups,
    _In_ uint32_t             count)
{
    oserr_t firstError = OS_EOK;

    for (uint32_t i = 0; i < count; i++) {
        oserr_t status = DMARecoveryGroupAcquire(groups[i]);

        if (status != OS_EOK) {
            ERROR("__AcquireGroupReferencesLocked: group %llu reference failed: %u",
                  (unsigned long long)groups[i]->ID, status);
            groups[i] = NULL;
            if (firstError == OS_EOK) {
                firstError = status;
            }
        }
    }
    return firstError;
}

// Call with no manager or group lock held. Cancels every referenced group in
// the list and releases the references. Every group is attempted, even after a
// failure. Returns the first cancellation error, or OS_EOK.
static oserr_t
__CancelAndReleaseGroups(
    _In_ DMARecoveryGroup_t** groups,
    _In_ uint32_t             count)
{
    oserr_t firstError = OS_EOK;

    for (uint32_t i = 0; i < count; i++) {
        oserr_t status;

        if (groups[i] == NULL) {
            continue;
        }

        status = __CancelBlockedGroup(groups[i]);
        if (status != OS_EOK) {
            ERROR("__CancelAndReleaseGroups: group %llu cancellation incomplete: %u",
                  (unsigned long long)groups[i]->ID, status);
            if (firstError == OS_EOK) {
                firstError = status;
            }
        }
        DMARecoveryGroupRelease(&groups[i]);
    }
    return firstError;
}

oserr_t
DMARecoveryBlockFailedUnits(
    _In_ DMAManager_t* manager)
{
    DMARecoveryGroup_t* groups[DMA_MANAGER_MAX_ATTACHMENTS];
    uint32_t            count = 0;
    unsigned int        sequence = DMAIOMMUGetFailureSequence();
    oserr_t             firstError;
    oserr_t             status;

    MutexLock(&manager->Lock);
    foreach (node, &manager->Domains) {
        DMATranslatedDomain_t* domain = node->value;

        // A Closing domain has no attachments. Its address space may be freed
        // while this lock is not held, so do not read the pointer, not even to
        // check the health of the unit.
        if (domain->State != DMATranslatedDomainReady) {
            continue;
        }

        status = DMAAddressSpaceCheck(domain->AddressSpace);
        if (status != OS_EOK) {
            __BlockGroupsOfUnitLocked(manager, domain->Unit, groups, &count);
        }
    }

    // Every affected group is already blocked and has its stop event queued, so
    // a failed reference cannot leave a group half handled. Only referenced
    // groups are used after the unlock.
    firstError = __AcquireGroupReferencesLocked(groups, count);
    MutexUnlock(&manager->Lock);

    status = __CancelAndReleaseGroups(groups, count);
    if (firstError == OS_EOK) {
        firstError = status;
    }

    if (count != 0) {
        // Notify even if every reference or cancellation failed. The stop events
        // are already queued, so polling still sees them, and the next event
        // read retries the cancellation. A pass that found no group to cancel
        // queued no event and notifies no one.
        DMAManagerNotifyEvents(manager, __func__);
    }

    // Publish only the sequence sampled before the scan. A fault arriving
    // during this pass must trigger another pass, as must incomplete cancellation.
    if (firstError == OS_EOK) {
        atomic_store(&manager->CheckedFailureSequence, sequence);
    }
    return firstError;
}

// Removes the binding's operation from the group count. Returns true if the
// group is Blocked, which means a stop may be waiting for the count to drop.
static bool
__RemoveBindingOperation(
    _In_        DMABinding_t*                  binding,
    _InOut_Opt_ enum DMABindingOperationCount* countState)
{
    DMARecoveryGroup_t* group = binding->Group;
    bool                blocked;

    SpinlockAcquireIrq(&group->Access.Lock);
    DMARecoveryRemoveOperationLocked(&group->Access);
    if (countState != NULL) {
        *countState = DMABindingOperationCountIdle;
    }
    blocked = group->Access.State == DMARecoveryBlocked;
    SpinlockReleaseIrq(&group->Access.Lock);
    return blocked;
}

// Reads the stop progress of a Blocked group. retryOut is set when another
// cancel pass is needed, and drainedOut when no operations are left.
static void
__ReadBlockedGroupProgress(
    _In_  DMARecoveryGroup_t* group,
    _Out_ bool*               retryOut,
    _Out_ bool*               drainedOut)
{
    MutexLock(&group->Lock);
    *retryOut = __CancelPassNeededLocked(group);
    *drainedOut = group->Access.State == DMARecoveryBlocked && group->Access.Operations == 0;
    MutexUnlock(&group->Lock);
}

// Queues the stop required event again once the Blocked group has no running
// operations. Returns true if an event was queued and watchers need a signal.
static bool
__QueueStopWhenDrained(
    _In_ DMABinding_t* binding)
{
    DMAManager_t*       manager = binding->Manager;
    DMARecoveryGroup_t* group = binding->Group;
    bool                queued = false;

    MutexLock(&manager->Lock);
    MutexLock(&group->Lock);
    if (manager->State == DMAManagerLive && group->Access.State == DMARecoveryBlocked &&
        group->Access.Operations == 0) {
        __QueueGroupEventLocked(manager, group, DMA_ATTACHMENT_STOP_REQUIRED);
        queued = true;
    }
    MutexUnlock(&group->Lock);
    MutexUnlock(&manager->Lock);
    return queued;
}

void
DMARecoveryEndBindingOperation(
    _In_        DMABinding_t*                  binding,
    _InOut_Opt_ enum DMABindingOperationCount* countState)
{
    bool    retryCancellation;
    bool    drained;
    oserr_t status;

    // Propagate newly reported failures before the count drops. The unchanged
    // sequence path reads atomics and does not take a manager or group mutex.
    status = DMARecoveryCheckFailures(binding->Manager);
    if (status != OS_EOK) {
        ERROR("DMABindingEndOperation: failure propagation for binding %u failed: %u",
              binding->ID, status);
    }

    if (!__RemoveBindingOperation(binding, countState)) {
        return;
    }

    __ReadBlockedGroupProgress(binding->Group, &retryCancellation, &drained);

    // A release operation that overlapped the first cancel pass just finished.
    // Run another cancel pass outside the locks so any waiting contexts get
    // cancelled even if the manager has closed.
    if (retryCancellation) {
        DMARecoveryCancel(binding->Group);
    }

    if (drained && __QueueStopWhenDrained(binding)) {
        DMAManagerNotifyEvents(binding->Manager, __func__);
    }
}

void
DMABindingEndOperation(
    _In_ DMABinding_t* binding)
{
    DMARecoveryEndBindingOperation(binding, NULL);
}

oserr_t
DMAManagerPrepareStop(
    _In_  DMAManager_t*      manager,
    _In_  uint64_t           attachmentID,
    _Out_ OSDmaStopTicket_t* ticketOut)
{
    DMARecoveryGroup_t* group = NULL;
    DMAAttachment_t*    attachment = NULL;
    oserr_t             status;

    if (attachmentID == 0) {
        WARNING("DMAManagerPrepareStop: stop request for manager %u rejected, attachment ID must be non-zero", manager->ID);
        return OS_EINVALPARAMS;
    }

    MutexLock(&manager->Lock);
    if (manager->State != DMAManagerLive) {
        WARNING("DMAManagerPrepareStop: stop request for attachment %llu refused, manager %u is not live",
                (unsigned long long)attachmentID, manager->ID);
        status = OS_ECANCELLED;
        goto unlock;
    }

    foreach (node, &manager->Registry.Attachments) {
        DMAAttachment_t* candidate = node->value;

        if (candidate->ID == attachmentID) {
            attachment = candidate;
            break;
        }
    }

    if (attachment == NULL) {
        WARNING("DMAManagerPrepareStop: stop request for attachment %llu on manager %u failed, no such attachment",
                (unsigned long long)attachmentID, manager->ID);
        status = OS_ENOENT;
        goto unlock;
    }

    status = DMARecoveryGroupAcquire(attachment->RecoveryGroup);
    if (status != OS_EOK) {
        ERROR("DMAManagerPrepareStop: group %llu reference for attachment %llu failed: %u",
              (unsigned long long)attachment->RecoveryGroup->ID,
              (unsigned long long)attachmentID, status);
        goto unlock;
    }
    group = attachment->RecoveryGroup;

    DMARecoveryBlockLocked(manager, group);
    MutexLock(&group->Lock);
    *ticketOut = (OSDmaStopTicket_t) { group->ID, group->Stop.Round };
    MutexUnlock(&group->Lock);

unlock:
    MutexUnlock(&manager->Lock);
    if (group != NULL) {
        DMARecoveryCancel(group);
        DMARecoveryGroupRelease(&group);
    }
    return status;
}

// Look up the group named by a stop ticket and take a reference on it. The
// group is looked up in the manager's current list, so an old ticket from
// before a group rebuild cannot match a detached group. Returns OS_ECANCELLED
// if the manager is not live, OS_ENOENT if no group has this ID, or the error
// from taking the reference.
static oserr_t
__AcquireGroupByID(
    _In_  DMAManager_t*        manager,
    _In_  uint64_t             groupID,
    _Out_ DMARecoveryGroup_t** groupOut)
{
    DMARecoveryGroup_t* group = NULL;
    oserr_t             status;

    MutexLock(&manager->Lock);
    if (manager->State != DMAManagerLive) {
        WARNING("__AcquireGroupByID: stop ticket for group %llu refused, manager %u is not live",
                (unsigned long long)groupID, manager->ID);
        status = OS_ECANCELLED;
        goto unlock;
    }

    foreach (node, &manager->Registry.Groups) {
        DMARecoveryGroup_t* candidate = node->value;

        if (candidate->ID == groupID) {
            group = candidate;
            break;
        }
    }

    if (group == NULL) {
        WARNING("__AcquireGroupByID: stop ticket for group %llu on manager %u refused, no such group",
                (unsigned long long)groupID, manager->ID);
        status = OS_ENOENT;
        goto unlock;
    }

    status = DMARecoveryGroupAcquire(group);
    if (status != OS_EOK) {
        ERROR("__AcquireGroupByID: group %llu reference for a stop ticket failed: %u",
              (unsigned long long)groupID, status);
        goto unlock;
    }
    *groupOut = group;

unlock:
    MutexUnlock(&manager->Lock);
    return status;
}

// Hold manager->Lock and group->Lock. Decides whether cleanup can start for
// the stop round named by the ticket. The checks run again here because the
// locks were dropped while the cancel pass ran.
//
// Returns OS_EOK and sets *cleanupOut when the group moved to StopCleaning.
// Then contexts holds one reference for each context to clean up, and the
// caller must release them. Returns OS_EOK without setting *cleanupOut if the
// group is already cleaned. Returns OS_ECANCELLED for an outdated ticket or a
// closed manager, OS_EBUSY while operations or a cancel pass are still running,
// or the last cancellation error.
static oserr_t
__BeginStopCleanupLocked(
    _In_  DMAManager_t*              manager,
    _In_  DMARecoveryGroup_t*        group,
    _In_  const OSDmaStopTicket_t*   ticket,
    _Out_ __DMARecoveryContextRef_t* contexts,
    _Out_ uint32_t*                  countOut,
    _Out_ bool*                      cleanupOut)
{
    oserr_t status;

    if (manager->State != DMAManagerLive || group->Stop.Round != ticket->Epoch ||
        group->Access.State == DMARecoveryLive) {
        return OS_ECANCELLED;
    }

    if (group->Access.State == DMARecoveryStopCleaned) {
        return OS_EOK;
    }

    if (group->Access.Operations != 0 || group->Stop.Phase != DMARecoveryStopIdle) {
        return OS_EBUSY;
    }

    if (group->Stop.CancellationError != OS_EOK) {
        return group->Stop.CancellationError;
    }

    status = __CollectContextsLocked(group, contexts, countOut);
    if (status != OS_EOK) {
        ERROR("__BeginStopCleanupLocked: __CollectContextsLocked group %llu, epoch %llu failed: %u",
              (unsigned long long)ticket->RecoveryGroup, (unsigned long long)ticket->Epoch, status);
        return status;
    }

    // A release call can enter a blocked group right while contexts are being
    // collected. Lock Access.Lock to freeze new releases, confirm Operations
    // is still zero, and move Access.State to StopCleaning before touching any mapping.
    SpinlockAcquireIrq(&group->Access.Lock);
    if (group->Access.Operations != 0) {
        SpinlockReleaseIrq(&group->Access.Lock);
        return OS_EBUSY;
    }
    group->Access.State = DMARecoveryStopCleaning;
    SpinlockReleaseIrq(&group->Access.Lock);
    group->Stop.Phase = DMARecoveryStopCleanup;

    *cleanupOut = true;
    return OS_EOK;
}

// Release the context references taken by __BeginStopCleanupLocked without
// touching the contexts' mappings.
static void
__ReleaseContexts(
    _In_ __DMARecoveryContextRef_t* contexts,
    _In_ uint32_t                   count)
{
    for (uint32_t i = 0; i < count; i++) {
        contexts[i].Ops->Release(contexts[i].Pointer);
    }
}

// Tell each context to free its mappings, then release the references taken by
// __BeginStopCleanupLocked. Every context is attempted, even after a failure.
// Returns the first cleanup error, or OS_EOK.
static oserr_t
__CleanContexts(
    _In_ const OSDmaStopTicket_t*   ticket,
    _In_ __DMARecoveryContextRef_t* contexts,
    _In_ uint32_t                   count)
{
    oserr_t firstError = OS_EOK;

    for (uint32_t i = 0; i < count; i++) {
        oserr_t status = contexts[i].Ops->CompleteStop(contexts[i].Pointer);

        if (status != OS_EOK) {
            ERROR("__CleanContexts: context CompleteStop group %llu, epoch %llu, context %p failed: %u",
                  (unsigned long long)ticket->RecoveryGroup, (unsigned long long)ticket->Epoch,
                  contexts[i].Pointer, status);
            if (firstError == OS_EOK) {
                firstError = status;
            }
        }
        contexts[i].Ops->Release(contexts[i].Pointer);
    }
    return firstError;
}

// Record the result of a cleanup pass. On success the group becomes Cleaned. On
// failure the group returns to StopConfirmed, so the service can retry with the
// same ticket, and a cleanup failed event is queued for every attachment.
static void
__FinishStopCleanup(
    _In_ DMAManager_t*       manager,
    _In_ DMARecoveryGroup_t* group,
    _In_ oserr_t             cleanupStatus)
{
    bool notifyManager = false;

    MutexLock(&manager->Lock);
    MutexLock(&group->Lock);
    group->Stop.Phase = DMARecoveryStopIdle;

    SpinlockAcquireIrq(&group->Access.Lock);
    if (cleanupStatus == OS_EOK) {
        group->Access.State = DMARecoveryStopCleaned;
    } else {
        group->Access.State = DMARecoveryStopConfirmed;
    }
    SpinlockReleaseIrq(&group->Access.Lock);

    if (cleanupStatus == OS_EOK) {
        TRACE("__FinishStopCleanup: recovery group %llu cleaned, stop round %llu",
              (unsigned long long)group->ID, (unsigned long long)group->Stop.Round);
    } else {
        WARNING("__FinishStopCleanup: recovery group %llu cleanup failed: %u, retry with the same ticket",
                (unsigned long long)group->ID, cleanupStatus);
        __QueueGroupEventLocked(manager, group, DMA_ATTACHMENT_CLEANUP_FAILED);
        notifyManager = manager->State == DMAManagerLive;
    }
    MutexUnlock(&group->Lock);
    MutexUnlock(&manager->Lock);

    if (notifyManager) {
        DMAManagerNotifyEvents(manager, __func__);
    }
}

oserr_t
DMAManagerCompleteStop(
    _In_ DMAManager_t*            manager,
    _In_ const OSDmaStopTicket_t* ticket)
{
    DMARecoveryGroup_t*       group = NULL;
    __DMARecoveryContextRef_t contexts[DMA_MANAGER_MAX_ATTACHMENTS];
    uint32_t                  count = 0;
    oserr_t                   status;
    oserr_t                   propagationStatus;
    bool                      outdated;
    bool                      cleanup = false;

    if (ticket->RecoveryGroup == 0 || ticket->RecoveryGroup == UINT64_MAX ||
        ticket->Epoch == 0 || ticket->Epoch == UINT64_MAX) {
        WARNING("DMAManagerCompleteStop: stop completion for manager %u rejected, bad ticket group %llu, epoch %llu",
                manager->ID, (unsigned long long)ticket->RecoveryGroup,
                (unsigned long long)ticket->Epoch);
        return OS_EINVALPARAMS;
    }

    status = __AcquireGroupByID(manager, ticket->RecoveryGroup, &group);
    if (status != OS_EOK) {
        return status;
    }

    // Check the ticket before cancelling so an outdated ticket does nothing.
    // A blocked group keeps the same stop round (Round), and we recheck after relocking.
    MutexLock(&group->Lock);
    outdated = group->Stop.Round != ticket->Epoch || group->Access.State == DMARecoveryLive;
    MutexUnlock(&group->Lock);
    if (outdated) {
        WARNING("DMAManagerCompleteStop: stop completion for group %llu refused, epoch %llu is outdated",
                (unsigned long long)ticket->RecoveryGroup, (unsigned long long)ticket->Epoch);
        status = OS_ECANCELLED;
        goto release;
    }

    DMARecoveryCancel(group);

    MutexLock(&manager->Lock);
    MutexLock(&group->Lock);
    status = __BeginStopCleanupLocked(
        manager,
        group,
        ticket,
        contexts,
        &count,
        &cleanup
    );
    MutexUnlock(&group->Lock);
    MutexUnlock(&manager->Lock);
    if (status != OS_EOK) {
        // Contexts collected before the failure still hold a reference.
        __ReleaseContexts(contexts, count);
        if (status == OS_EBUSY) {
            // Expected while operations or a cancel pass are still running, for
            // example while the handles of an ended driver are cleaned up.
            TRACE("DMAManagerCompleteStop: group %llu, epoch %llu is still busy, "
                  "the caller tries again with the same ticket",
                  (unsigned long long)ticket->RecoveryGroup, (unsigned long long)ticket->Epoch);
        } else {
            WARNING("DMAManagerCompleteStop: stop completion for group %llu, epoch %llu not ready: %u",
                    (unsigned long long)ticket->RecoveryGroup, (unsigned long long)ticket->Epoch,
                    status);
        }
        goto release;
    }

    if (!cleanup) {
        // The group was already cleaned by an earlier call, nothing to do.
        goto release;
    }

    // The contexts are cleaned outside the locks, because freeing their
    // mappings can wait for the hardware. The first error is kept.
    status = __CleanContexts(ticket, contexts, count);
    __FinishStopCleanup(manager, group, status);

release:
    DMARecoveryGroupRelease(&group);

    // Stop cleanup runs without a counted operation, so nothing else would run
    // the failure pass for it. A device removal or a cleanup callback may have
    // failed a unit that other, still live, recovery groups depend on. Run the
    // failure pass here to block them.
    propagationStatus = DMARecoveryBlockFailedUnits(manager);
    if (propagationStatus != OS_EOK) {
        ERROR("DMAManagerCompleteStop: failure propagation for manager %u failed: %u",
              manager->ID, propagationStatus);
    }
    return status;
}
