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
 * Driver-binding data-plane interface for DMA device contexts. Lets the
 * DMA-SHM bridge attach a device context to a driver binding, admit running
 * DMA operations, lock region commits, and revoke a recovery group.
 */

#ifndef __DMA_BINDING_H__
#define __DMA_BINDING_H__

#include <os/types/dma_attachment.h>

// Forward declarations for opaque types
DECL_STRUCT(DMAAddressSpace);
DECL_STRUCT(DMABinding);

/**
 * @brief Callbacks used by DMA recovery to reference, revoke, and clean up a bound context.
 *
 * Decouples the DMA layer from shared-memory (SHM) device context types so
 * recovery code can stop and clean up bound contexts without depending on SHM.
 *
 * Lock contract:
 * - Acquire runs while manager->Lock and group->Lock are held. It must be a
 *   lock-free atomic reference increment and return OS_ECANCELLED if the
 *   context's reference count has already reached zero. It must never take any
 *   mutex or call back into DMA code.
 * - Release, Revoke, and CompleteStop run outside all DMA manager, recovery
 *   group, and access locks while the caller holds a reference acquired through
 *   Acquire. Release drops that reference.
 */
typedef struct DMABindingContextOps {
    oserr_t (*Acquire)(_In_ void* context);
    void    (*Release)(_In_ void* context);
    oserr_t (*Revoke)(_In_ void* context);
    oserr_t (*CompleteStop)(_In_ void* context);
} DMABindingContextOps_t;

/**
 * @brief Admission mode for counting an active DMA operation on a binding.
 *
 * Start:          Normal context or mapping operation (map, query, submit).
 *                 Requires the binding, recovery group, and IOMMU unit to be live.
 * Release:        Unmapping or freeing an existing mapping. Allowed after
 *                 hardware stop is confirmed, unless stop cleanup is running.
 * RegionStart:    Starting a transfer on a pre-allocated DMA region token.
 *                 Requires a live context, binding, recovery group, and unit.
 * RegionComplete: Finishing an active transfer on a DMA region token. Allowed
 *                 after the group blocks or closes, unless stop cleanup runs.
 */
enum DMABindingOperationMode {
    DMABindingOperationStart,
    DMABindingOperationRelease,
    DMABindingOperationRegionStart,
    DMABindingOperationRegionComplete
};

/**
 * @brief Reports whether hardware stop was already confirmed when a release started.
 */
enum DMABindingStopState {
    DMABindingStopNone = 0,
    DMABindingStopConfirmed
};

/**
 * @brief Tracks whether a region syscall currently holds a count in the recovery group.
 */
enum DMABindingOperationCount {
    DMABindingOperationCountIdle = 0,
    DMABindingOperationCountActive
};

/**
 * @brief Settings for a new device context, plus the address space it will use.
 *
 * Holds the cache policy, the highest device address and one referenced
 * address space. They do not change afterwards. A direct binding creates its
 * own private space. A domain binding adds a reference to the domain's shared
 * space. The context drops its reference to AddressSpace after its last
 * mapping is gone.
 */
typedef struct DMABindingContextConfig {
    enum SHMDeviceCachePolicy CachePolicy;
    uint64_t                  AddressLimit;
    DMAAddressSpace_t*        AddressSpace;
} DMABindingContextConfig_t;

/**
 * @brief Attaches a new bound DMA context to a driver's binding handle.
 *
 * Verifies that the caller holds the binding handle, belongs to its security
 * group, and passed the exact generation. On success, it takes a binding
 * reference and counts this open as a running operation, so a stop pass waits
 * for it to finish. It also gives the caller a reference to the address space
 * in configurationOut. AddressLimit is the lower of the attachment's limit and
 * the limit the caller asked for. On failure the outputs are unchanged and the
 * counted open is undone. The address space is set up while no manager, group
 * or UpdateLock lock is held. The caller must initialize context before this
 * call, because cancellation may look at it while the open is running.
 *
 * @param handle           Driver's binding handle ID.
 * @param parameters       Bound open parameters including generation and address limit.
 * @param context          Opaque caller context tracked by this binding.
 * @param contextOps       Non-NULL callback table for recovery operations on context.
 *                         Must stay valid until DMABindingDetachContext returns.
 * @param bindingOut       Receives the referenced binding on success.
 * @param configurationOut Receives the cache policy, address limit, and space reference.
 * @return OS_EOK on success, or a validation, permission, state, or memory error.
 */
KERNELAPI oserr_t KERNELABI
DMABindingAttachContext(
    _In_  uuid_t                            handle,
    _In_  const OSDmaBoundOpenParameters_t* parameters,
    _In_  void*                             context,
    _In_  const DMABindingContextOps_t*     contextOps,
    _Out_ DMABinding_t**                    bindingOut,
    _Out_ DMABindingContextConfig_t*        configurationOut);

/**
 * @brief Finishes opening a bound context once its handle is copied to user space.
 *
 * Rechecks that the binding is still live and lowers the active operation count
 * added by DMABindingAttachContext.
 *
 * @param binding Binding returned by DMABindingAttachContext.
 * @return OS_EOK on success, or OS_ECANCELLED if the binding, group, or unit stopped.
 */
KERNELAPI oserr_t KERNELABI
DMABindingPublishContext(
    _In_ DMABinding_t* binding);

/**
 * @brief Detaches a context from its binding and drops the context's binding reference.
 *
 * Call only when freeing the context (after all mappings are gone) or when
 * cancelling an open that failed. If the context never finished publishing,
 * this also clears the setup operation count. Drops references outside all
 * manager and group locks.
 *
 * @param binding Pointer to the binding reference, cleared to NULL. No-op if NULL.
 * @param context Context pointer previously passed to DMABindingAttachContext.
 */
KERNELAPI void KERNELABI
DMABindingDetachContext(
    _InOut_ DMABinding_t** binding,
    _In_    void*          context);

/**
 * @brief Checks permission and counts a new DMA operation on a bound context.
 *
 * DMABindingOperationStart (creating mappings, reading segments, or starting
 * transfers) requires the recovery group to be live. DMABindingOperationRelease
 * (unmapping existing mappings) is also allowed after hardware stop is
 * confirmed, provided no stop-cleanup pass is currently running. Returns
 * OS_EOVERFLOW if the counter would wrap. On success, when stopStateOut is
 * non-NULL, it receives DMABindingStopConfirmed when hardware stop was already
 * confirmed at the time the operation was counted.
 *
 * @param binding      Binding attached to the device context.
 * @param mode         Operation mode (DMABindingOperationStart or DMABindingOperationRelease).
 * @param stopStateOut Optional output receiving the stop confirmation state.
 * @return OS_EOK on success, OS_EBUSY while stopping or cleaning up,
 *         OS_ECANCELLED if the binding, group, or unit stopped, or OS_EOVERFLOW.
 */
KERNELAPI oserr_t KERNELABI
DMABindingBeginOperation(
    _In_     DMABinding_t*                binding,
    _In_     enum DMABindingOperationMode mode,
    _Out_Opt_ enum DMABindingStopState*   stopStateOut);

/**
 * @brief Rechecks that a bound context is still live before committing work.
 *
 * @param binding Binding attached to the device context.
 * @return OS_EOK if live, or OS_ECANCELLED if the binding, group, or unit stopped.
 */
KERNELAPI oserr_t KERNELABI
DMABindingCheckOperation(
    _In_ DMABinding_t* binding);

/**
 * @brief Lowers the active operation count for one finished operation.
 *
 * If the recovery group is blocked and this was the last active operation,
 * triggers another cancellation and event pass so a waiting stop request can
 * proceed.
 *
 * @param binding Binding attached to the device context.
 */
KERNELAPI void KERNELABI
DMABindingEndOperation(
    _In_ DMABinding_t* binding);

/**
 * @brief Blocks the whole recovery group and cuts off all of its bound contexts.
 *
 * Cancels contexts after dropping manager and group locks.
 *
 * @param binding Binding whose recovery group should be blocked and revoked.
 */
KERNELAPI void KERNELABI
DMABindingRevoke(
    _In_ DMABinding_t* binding);

/**
 * @brief Registers a region DMA call as an active operation on a binding.
 *
 * Calls on a region session (starting a transfer or finishing one) must keep
 * the recovery group from tearing down the mapping while the syscall runs.
 * Holding the open region session keeps the mapping and its binding valid.
 *
 * For DMABindingOperationRegionStart (starting new DMA work), the binding, its
 * recovery group, and any attached IOMMU unit must all be live. For
 * DMABindingOperationRegionComplete (finishing work that already started), the
 * call is still allowed after the group is blocked or closed, as long as stop
 * cleanup is not currently running.
 *
 * @param binding    Binding attached to the session's device context.
 * @param mode       DMABindingOperationRegionStart or DMABindingOperationRegionComplete.
 * @param countState Must be DMABindingOperationCountIdle on entry. Set to
 *                   DMABindingOperationCountActive when this call adds to the
 *                   group's active operation count, and left idle on error.
 * @return OS_EOK on success, OS_EBUSY while stop cleanup is running,
 *         OS_ECANCELLED if the binding or group cannot accept the call, or an
 *         IOMMU failure or counter overflow error.
 */
KERNELAPI oserr_t KERNELABI
DMABindingBeginRegionOperation(
    _In_    DMABinding_t*                  binding,
    _In_    enum DMABindingOperationMode   mode,
    _InOut_ enum DMABindingOperationCount* countState);

/**
 * @brief Removes a region operation from the group's active operation count.
 *
 * Clears *countState to DMABindingOperationCountIdle. If the recovery group is
 * blocked waiting to stop and this was the last running operation, this runs
 * another cancel pass and notifies the manager so stop cleanup can continue.
 * Calling this when *countState is already idle does nothing.
 *
 * @param binding    Binding passed to DMABindingBeginRegionOperation.
 * @param countState State tracking whether this call is currently counted.
 */
KERNELAPI void KERNELABI
DMABindingEndRegionOperation(
    _In_    DMABinding_t*                  binding,
    _InOut_ enum DMABindingOperationCount* countState);

/**
 * @brief Locks a binding's group spinlock right before flipping a region token active.
 *
 * Cache syncing runs before this call without holding any spinlock. This lock
 * then verifies that the binding, recovery group, and IOMMU unit are still
 * live at the instant the transfer is committed.
 *
 * On success, the spinlock stays held with interrupts disabled, so only fast
 * token metadata updates (and nested session->Lock) may run before
 * DMABindingUnlockRegionCommit. On failure, the spinlock is released and
 * interrupts are restored.
 *
 * @param binding Binding attached to the session's device context.
 * @return OS_EOK if live (caller must call DMABindingUnlockRegionCommit), or an
 *         error if the binding, group, or IOMMU unit stopped.
 */
KERNELAPI oserr_t KERNELABI
DMABindingLockRegionCommit(
    _In_ DMABinding_t* binding);

/**
 * @brief Releases the spinlock taken by DMABindingLockRegionCommit and restores interrupts.
 *
 * @param binding Same binding passed to DMABindingLockRegionCommit.
 */
KERNELAPI void KERNELABI
DMABindingUnlockRegionCommit(
    _In_ DMABinding_t* binding);

#endif //!__DMA_BINDING_H__
