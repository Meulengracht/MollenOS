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
 * Internal recovery-group, driver-binding, and stop-round declarations shared
 * across files in kernel/memory/dma/.
 */

#ifndef __DMA_RECOVERY_INTERNAL_H__
#define __DMA_RECOVERY_INTERNAL_H__

#include <dma/binding.h>
#include <mutex.h>
#include <spinlock.h>
#include <stdatomic.h>

#include "manager_internal.h"

DECL_STRUCT(MSContextSecurity);

// Gate states controlling whether drivers in a recovery group can start DMA.
// Live:          normal operation. New DMA operations can begin.
// Blocked:       stop requested. New operations are refused while running ones drain.
// StopConfirmed: hardware stop confirmed, cleanup not currently running (retryable).
// StopCleaning:  hardware stop confirmed and stop cleanup is running exclusively.
// StopCleaned:   context cleanup succeeded after the stop. Ready to become Live again.
enum DMARecoveryState {
    DMARecoveryLive,
    DMARecoveryBlocked,
    DMARecoveryStopConfirmed,
    DMARecoveryStopCleaning,
    DMARecoveryStopCleaned
};

// Whether the manager that holds a recovery group is still open.
// Open:   the manager has not closed.
// Closed: the manager closed; new operations and retries are refused.
enum DMARecoveryManagerState {
    DMARecoveryManagerOpen = 0,
    DMARecoveryManagerClosed
};

/**
 * @brief Tracks whether new DMA work can start and how many operations are running.
 * Lock protects the state, the operation count, and cleanup exclusion. IRQs stay
 * disabled only during these short updates. Slow paths may read the atomic
 * fields under group->Lock. They must also take Lock before changing them.
 */
typedef struct DMARecoveryOperationState {
    Spinlock_t                           Lock;
    _Atomic(enum DMARecoveryState)       State;
    atomic_uint                          Operations;
    _Atomic(enum DMARecoveryManagerState) ManagerState;
} DMARecoveryOperationState_t;

/**
 * @brief Which cleanup or cancel step is currently running in this stop round.
 * Hold group->Lock.
 */
enum DMARecoveryStopPhase {
    DMARecoveryStopIdle,
    DMARecoveryStopCancelling,
    DMARecoveryStopCancelAgain,
    DMARecoveryStopCleanup
};

/**
 * @brief Stop round counter, active cleanup step, and last cancellation result.
 *
 * Hold group->Lock. Both cancellation phases block cleanup until they finish.
 * If cleanup fails, Phase goes back to Idle while Access.State returns to
 * DMARecoveryStopConfirmed so the manager can retry cleanup with the same ticket.
 */
typedef struct DMARecoveryStop {
    uint64_t                  Round;
    oserr_t                   CancellationError;
    enum DMARecoveryStopPhase Phase;
} DMARecoveryStop_t;

/**
 * @brief Group of devices that share a bus path or reset line and must stop together.
 *
 * Kept alive by internal references from the manager's group list and from
 * bindings. Because every caller already keeps the manager alive, the group
 * holds no reference back to Manager.
 *
 * Locking order: always take manager->Lock before group->Lock. Callers that
 * only check or count operations take Access.Lock. When nested, Access.Lock
 * comes after these mutexes. Never take a mutex, invoke context callbacks, log,
 * or scan attachments with the spinlock held. Drop the mutexes before
 * cancelling contexts or freeing mappings.
 */
typedef struct DMARecoveryGroup {
    element_t                   Link;
    DMAManager_t*               Manager;
    uint64_t                    ID;
    atomic_uint                 References;
    Mutex_t                     Lock;
    DMARecoveryOperationState_t Access;
    DMARecoveryStop_t           Stop;
} DMARecoveryGroup_t;

// Lifecycle states for a driver's binding handle to an attachment.
enum DMABindingState {
    DMABindingPreparing,
    DMABindingLive,
    DMABindingClosed
};

// Tracks whether a bound device context is attached to a binding.
enum DMABindingContextPhase {
    DMABindingContextNone,
    DMABindingContextPreparing,
    DMABindingContextLive
};

/**
 * @brief Points to the driver's open context and its callback table without keeping it alive.
 * Pointer and Ops require group->Lock. Phase changes also take Access.Lock so
 * fast operation admission can read Phase without taking the mutex.
 */
typedef struct DMABindingContextState {
    void*                               Pointer;
    const DMABindingContextOps_t*       Ops;
    _Atomic(enum DMABindingContextPhase) Phase;
} DMABindingContextState_t;

/**
 * @brief Driver binding handle and its link back to the manager and attachment.
 *
 * Attachment stays NULL until DMAManagerPublishBinding runs. Group is acquired
 * before creating the handle so even an unpublished binding can lock group->Lock.
 */
typedef struct DMABinding {
    uuid_t                        ID;
    DMAManager_t*                 Manager;
    DMAAttachment_t*              Attachment;
    uint64_t                      OwnerSecurityID;
    uint64_t                      RequestId;
    uint64_t                      Generation;
    _Atomic(enum DMABindingState) State;
    DMARecoveryGroup_t*           Group;
    DMABindingContextState_t      Context;
} DMABinding_t;

/**
 * @brief Prepared binding update waiting to be published or cancelled.
 *
 * UpdateLock stays held while this exists. DriverSecurity keeps the driver's
 * security context alive until finished, and Binding holds a handle reference.
 */
typedef struct DMABindingRegistration {
    DMAManager_t*            Manager;
    DMAAttachment_t*         Attachment;
    DMABinding_t*            Binding;
    MSContextSecurity_t*     DriverSecurity;
    enum DMARegistrationMode Mode;
} DMABindingRegistration_t;

/**
 * @brief Pairs an attachment with its proposed new recovery group ID (0 means removed).
 */
typedef struct DMARecoveryEntry {
    DMAAttachment_t* Attachment;
    uint64_t         RecoveryGroup;
} DMARecoveryEntry_t;

/**
 * @brief Prepared recovery group changes for adding or removing an attachment.
 */
typedef struct DMARecoveryUpdate {
    DMAManager_t*       Manager;
    uint32_t            Count;
    DMARecoveryEntry_t  Entries[DMA_MANAGER_MAX_ATTACHMENTS];
    uint32_t            NewCount;
    DMARecoveryGroup_t* NewGroups[DMA_MANAGER_MAX_ATTACHMENTS];
    uint32_t            OldCount;
    DMARecoveryGroup_t* OldGroups[DMA_MANAGER_MAX_ATTACHMENTS];
} DMARecoveryUpdate_t;

/**
 * @brief Computes the merged recovery group for adding a new attachment.
 *
 * Lock precondition: hold manager->UpdateLock, with manager->Lock unlocked.
 *
 * @param manager         Manager whose registry is being updated.
 * @param addedAttachment Newly allocated attachment not yet linked.
 * @param updateOut       Receives the prepared group update on success.
 * @return OS_EOK, OS_EBUSY, OS_EOVERFLOW, OS_EOOM, or OS_ECANCELLED.
 */
KERNELAPI oserr_t KERNELABI
DMARecoveryPrepareRegistration(
    _In_  DMAManager_t*         manager,
    _In_  DMAAttachment_t*      addedAttachment,
    _Out_ DMARecoveryUpdate_t** updateOut);

/**
 * @brief Computes the new recovery groups left behind when removing an attachment.
 *
 * Lock precondition: hold manager->UpdateLock, with manager->Lock unlocked.
 *
 * @param manager           Manager whose registry is being updated.
 * @param removedAttachment Attachment to remove from the registry.
 * @param updateOut         Receives the prepared group update on success.
 * @return OS_EOK, OS_EBUSY, OS_EOVERFLOW, OS_EOOM, or OS_ECANCELLED.
 */
KERNELAPI oserr_t KERNELABI
DMARecoveryPrepareRemoval(
    _In_  DMAManager_t*         manager,
    _In_  DMAAttachment_t*      removedAttachment,
    _Out_ DMARecoveryUpdate_t** updateOut);

/**
 * @brief Swaps the prepared recovery groups into place without allocating or failing.
 *
 * Lock precondition: hold manager->UpdateLock and manager->Lock.
 *
 * @param update Prepared update to commit.
 */
KERNELAPI void KERNELABI
DMARecoveryApplyUpdate(
    _In_ DMARecoveryUpdate_t* update);

/**
 * @brief Frees a prepared group update without changing any attachment.
 *
 * Lock precondition: call with manager->Lock unlocked.
 *
 * @param update Pointer to the update to free, cleared to NULL. No-op if NULL.
 */
KERNELAPI void KERNELABI
DMARecoveryDiscardUpdate(
    _InOut_ DMARecoveryUpdate_t** update);

/**
 * @brief Increments a recovery group's internal reference count if it is nonzero.
 *
 * Lock precondition: hold manager->Lock or an existing reference to group.
 *
 * @param group Recovery group to reference.
 * @return OS_EOK, OS_ECANCELLED if count is zero, or OS_EOVERFLOW if full.
 */
KERNELAPI oserr_t KERNELABI
DMARecoveryGroupAcquire(
    _In_ DMARecoveryGroup_t* group);

/**
 * @brief Drops a group reference and frees the group when the last one is gone.
 *
 * Lock precondition: call with group->Lock unlocked.
 *
 * @param group Pointer to the reference to drop, cleared to NULL. No-op if NULL.
 */
KERNELAPI void KERNELABI
DMARecoveryGroupRelease(
    _InOut_ DMARecoveryGroup_t** group);

/**
 * @brief Blocks the whole recovery group and closes its bindings under manager->Lock.
 *
 * Lock precondition: hold manager->Lock, with group->Lock unlocked.
 *
 * @param manager Manager owning group.
 * @param group   Recovery group to block.
 */
KERNELAPI void KERNELABI
DMARecoveryBlockLocked(
    _In_ DMAManager_t*       manager,
    _In_ DMARecoveryGroup_t* group);

/**
 * @brief Cancels all bound contexts in a blocked recovery group.
 *
 * Lock precondition: call with manager->Lock, group->Lock, and Access.Lock unlocked.
 *
 * @param group Blocked recovery group whose contexts should be revoked.
 */
KERNELAPI void KERNELABI
DMARecoveryCancel(
    _In_ DMARecoveryGroup_t* group);

/**
 * @brief Blocks recovery groups on failed Ready domains, then cancels them outside locks.
 *
 * Lock precondition: call with manager->Lock, group->Lock, and Access.Lock unlocked.
 *
 * @param manager Manager whose domains are scanned.
 * @return OS_EOK if every affected group was cancelled, or the first error.
 */
KERNELAPI oserr_t KERNELABI
DMARecoveryBlockFailedUnits(
    _In_ DMAManager_t* manager);

/**
 * @brief Propagates newly reported IOMMU failures before admitting or ending work.
 *
 * Lock precondition: call with manager->Lock, group->Lock, and Access.Lock unlocked.
 *
 * @param manager Manager to check against the global IOMMU failure sequence.
 * @return OS_EOK if unchanged or all affected groups were cancelled, or the first error.
 */
KERNELAPI oserr_t KERNELABI
DMARecoveryCheckFailures(
    _In_ DMAManager_t* manager);

/**
 * @brief Counts one more running operation in a recovery group under access->Lock.
 *
 * Lock precondition: hold access->Lock.
 *
 * @param access Group operation state to increment.
 * @return OS_EOK, or OS_EOVERFLOW if the counter is at UINT_MAX.
 */
KERNELAPI oserr_t KERNELABI
DMARecoveryAddOperationLocked(
    _In_ DMARecoveryOperationState_t* access);

/**
 * @brief Removes one running operation from a recovery group under access->Lock.
 *
 * Lock precondition: hold access->Lock. Operations must be nonzero.
 *
 * @param access Group operation state to decrement.
 */
KERNELAPI void KERNELABI
DMARecoveryRemoveOperationLocked(
    _In_ DMARecoveryOperationState_t* access);

/**
 * @brief Removes one admitted operation from a binding's recovery group and retries cancel if drained.
 *
 * Lock precondition: call with manager->Lock, group->Lock, and Access.Lock unlocked.
 *
 * @param binding    Binding whose operation is ending.
 * @param countState Optional region count state cleared to DMABindingOperationCountIdle.
 */
KERNELAPI void KERNELABI
DMARecoveryEndBindingOperation(
    _In_        DMABinding_t*                  binding,
    _InOut_Opt_ enum DMABindingOperationCount* countState);

/**
 * @brief Checks a referenced binding while group->Lock or Access.Lock is held.
 *
 * Lock precondition: hold group->Lock or group->Access.Lock.
 *
 * @param binding Binding to check.
 * @return OS_EOK if binding, group, and attached domain unit are live, or OS_ECANCELLED.
 */
KERNELAPI oserr_t KERNELABI
DMABindingCheckLiveLocked(
    _In_ DMABinding_t* binding);

/**
 * @brief Shared admission gate for normal, release, and region operations on a binding.
 *
 * Lock precondition: call with manager->Lock, group->Lock, and Access.Lock unlocked.
 *
 * @param binding      Binding to admit work on.
 * @param mode         Operation admission mode.
 * @param stopStateOut Optional output receiving whether stop was already confirmed.
 * @param countState   Optional region count state transitioned from Idle to Active.
 * @return OS_EOK, OS_EBUSY, OS_ECANCELLED, or OS_EOVERFLOW.
 */
KERNELAPI oserr_t KERNELABI
DMABindingAdmitOperation(
    _In_        DMABinding_t*                  binding,
    _In_        enum DMABindingOperationMode   mode,
    _Out_Opt_   enum DMABindingStopState*      stopStateOut,
    _InOut_Opt_ enum DMABindingOperationCount* countState);

/**
 * @brief Propagates failed IOMMU units for a manager, logging any propagation error.
 *
 * Lock precondition: call with manager->Lock, group->Lock, and Access.Lock unlocked.
 *
 * @param manager Manager to scan.
 */
KERNELAPI void KERNELABI
DMABindingBlockFailedUnits(
    _In_ DMAManager_t* manager);

#endif //!__DMA_RECOVERY_INTERNAL_H__
