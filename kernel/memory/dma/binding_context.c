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
 * Driver-context attachment and operation admission on DMA bindings. Links
 * DMA-SHM contexts to bindings, manages the fast-path operation gate, and
 * revokes recovery groups.
 */

#include <assert.h>
#include <debug.h>
#include <dma/address.h>
#include <handles/global.h>
#include <memoryspace.h>

#include "domain_internal.h"
#include "recovery_internal.h"

// Requires group->Lock or group->Access.Lock, and a binding reference. The
// binding and its recovery group must be live. For a domain member, the unit must not
// have failed. Returns OS_ECANCELLED, or the unit failure from
// DMAIOMMUUnitCheck. Sharing this helper ensures context publish and
// operation checks follow the exact same rules.
oserr_t
DMABindingCheckLiveLocked(
    _In_ DMABinding_t* binding)
{
    if (binding->State != DMABindingLive || binding->Group->Access.State != DMARecoveryLive) {
        return OS_ECANCELLED;
    }

    if (binding->Attachment->Domain != NULL) {
        // A domain always has a referenced unit. Its failure latch is safe to
        // read under Access.Lock and does not log or take the unit mutex.
        return DMAIOMMUUnitCheck(binding->Attachment->Domain->Unit);
    }
    return OS_EOK;
}

// Requires group->Lock. Checks that the caller may open a context on the
// binding, and if so reserves the binding for it. Only one context can be
// attached to a binding, and the count of running operations must have room
// for this open. From the moment the context pointer is set, a cancel pass can
// reach the new SHM context, which is set up but has no address space yet. So
// this open is counted as a running operation before the lock is dropped, and
// stop cleanup waits for it while the address space is created or referenced.
// The address limit is the lower of the attachment limit and the one the
// caller asked for. Returns OS_EPERMISSIONS for a binding owned by another
// caller, OS_ECANCELLED for an old generation or a stopped binding, OS_EBUSY if
// a context is already attached, or OS_EOVERFLOW.
static oserr_t
__ReserveContextLocked(
    _In_  DMABinding_t*                     binding,
    _In_  const MSContextSecurity_t*        caller,
    _In_  const OSDmaBoundOpenParameters_t* parameters,
    _In_  void*                             context,
    _In_  const DMABindingContextOps_t*     contextOps,
    _Out_ DMABindingContextConfig_t*        configurationOut)
{
    oserr_t status;

    if (binding->OwnerSecurityID != (uint64_t)caller->GlobalHandleID) {
        return OS_EPERMISSIONS;
    }

    if (binding->Generation != parameters->Generation) {
        return OS_ECANCELLED;
    }

    status = DMABindingCheckLiveLocked(binding);
    if (status != OS_EOK) {
        return status;
    }

    if (binding->Context.Pointer != NULL) {
        return OS_EBUSY;
    }

    configurationOut->CachePolicy = binding->Attachment->Configuration.CachePolicy;
    configurationOut->AddressLimit = binding->Attachment->Configuration.AddressLimit;
    if (parameters->AddressLimit < configurationOut->AddressLimit) {
        configurationOut->AddressLimit = parameters->AddressLimit;
    }

    SpinlockAcquireIrq(&binding->Group->Access.Lock);
    status = DMARecoveryAddOperationLocked(&binding->Group->Access);
    if (status == OS_EOK) {
        binding->Context.Pointer = context;
        binding->Context.Ops = contextOps;
        binding->Context.Phase = DMABindingContextPreparing;
    }
    SpinlockReleaseIrq(&binding->Group->Access.Lock);
    return status;
}

// Get the address space the binding's context will use. A device in a domain
// shares the domain's address space, so that one is referenced. Any other
// device gets a new direct address space built from its ranges. On success the
// caller holds one reference to configuration->AddressSpace.
static oserr_t
__AcquireAddressSpace(
    _In_    DMABinding_t*              binding,
    _InOut_ DMABindingContextConfig_t* configuration)
{
    oserr_t status;

    if (binding->Attachment->Domain != NULL) {
        // The domain cannot go away while its attachments exist, and this
        // binding keeps its attachment alive. So the domain's address space is
        // safe to reference here. All members of the domain share this one
        // space and its IOVA allocator.
        configuration->AddressSpace = binding->Attachment->Domain->AddressSpace;
        status = DMAAddressSpaceAcquire(configuration->AddressSpace);
        if (status != OS_EOK) {
            configuration->AddressSpace = NULL;
        }
        return status;
    }

    return DMAAddressSpaceCreateDirect(
        binding->Attachment->Configuration.Ranges,
        binding->Attachment->Configuration.RangeCount,
        &configuration->AddressSpace
    );
}

oserr_t
DMABindingAttachContext(
    _In_  uuid_t                            handle,
    _In_  const OSDmaBoundOpenParameters_t* parameters,
    _In_  void*                             context,
    _In_  const DMABindingContextOps_t*     contextOps,
    _Out_ DMABinding_t**                    bindingOut,
    _Out_ DMABindingContextConfig_t*        configurationOut)
{
    MSContextSecurity_t*      caller = MemorySpaceGetSecurityContext();
    DMABinding_t*             binding;
    DMABindingContextConfig_t configuration = { 0 };
    oserr_t                   status;

    if (parameters == NULL || parameters->Generation == 0 ||
        context == NULL || contextOps == NULL ||
        contextOps->Acquire == NULL || contextOps->Release == NULL ||
        contextOps->Revoke == NULL || contextOps->CompleteStop == NULL ||
        bindingOut == NULL || configurationOut == NULL) {
        WARNING("DMABindingAttachContext: context open on binding %u rejected, invalid arguments", handle);
        return OS_EINVALPARAMS;
    }

    if (caller == NULL) {
        WARNING("DMABindingAttachContext: context open on binding %u denied, the caller has no security context", handle);
        return OS_EPERMISSIONS;
    }

    status = AcquireHandleReferenceInContext(
        caller,
        handle,
        HandleTypeDMABinding,
        (void**)&binding
    );
    if (status != OS_EOK) {
        WARNING("DMABindingAttachContext: context open failed, binding reference %u unavailable: %u", handle, status);
        return status;
    }

    MutexLock(&binding->Group->Lock);
    status = __ReserveContextLocked(binding, caller, parameters, context, contextOps, &configuration);
    MutexUnlock(&binding->Group->Lock);
    if (status != OS_EOK) {
        if (status == OS_EOVERFLOW) {
            ERROR("DMABindingAttachContext: binding %u cannot open a context, the operation count is exhausted",
                  binding->ID);
        } else {
            WARNING("DMABindingAttachContext: context open on binding %u refused: %u", binding->ID, status);
        }
        DMABindingBlockFailedUnits(binding->Manager);
        ReleaseGlobalHandleChecked(binding->ID, __func__);
        return status;
    }

    status = __AcquireAddressSpace(binding, &configuration);
    if (status != OS_EOK) {
        ERROR("DMABindingAttachContext: address-space setup for binding %u failed: %u", binding->ID, status);
        goto cancel;
    }

    // Check once more that the binding and the unit are still healthy before
    // handing the address space to the caller.
    status = DMABindingCheckOperation(binding);
    if (status != OS_EOK) {
        WARNING("DMABindingAttachContext: context open on binding %u cancelled, binding is no longer usable: %u",
                binding->ID, status);
        DMAAddressSpaceRelease(&configuration.AddressSpace);
        goto cancel;
    }

    // Only fill in the outputs after setup succeeded. The context takes over
    // the address space reference. The caller finishes the open later, by
    // publishing the context or cancelling it.
    *configurationOut = configuration;
    *bindingOut = binding;
    return OS_EOK;

cancel:
    // Detaching also removes the running operation counted above.
    DMABindingBlockFailedUnits(binding->Manager);
    DMABindingDetachContext(&binding, context);
    return status;
}

oserr_t
DMABindingPublishContext(
    _In_ DMABinding_t* binding)
{
    oserr_t status;

    MutexLock(&binding->Group->Lock);
    SpinlockAcquireIrq(&binding->Group->Access.Lock);
    assert(binding->Context.Phase == DMABindingContextPreparing);

    status = DMABindingCheckLiveLocked(binding);
    if (status == OS_EOK) {
        binding->Context.Phase = DMABindingContextLive;
        DMARecoveryRemoveOperationLocked(&binding->Group->Access);
    }
    SpinlockReleaseIrq(&binding->Group->Access.Lock);
    MutexUnlock(&binding->Group->Lock);

    if (status != OS_EOK) {
        WARNING("DMABindingPublishContext: context publish on binding %u refused: %u", binding->ID, status);
    }

    DMABindingBlockFailedUnits(binding->Manager);
    return status;
}

void
DMABindingDetachContext(
    _InOut_ DMABinding_t** binding,
    _In_    void*          context)
{
    DMABinding_t* current = *binding;
    bool          preparing;

    if (current == NULL) {
        return;
    }

    *binding = NULL;

    MutexLock(&current->Group->Lock);
    assert(current->Context.Pointer == context);
    preparing = current->Context.Phase == DMABindingContextPreparing;

    SpinlockAcquireIrq(&current->Group->Access.Lock);
    current->Context.Pointer = NULL;
    current->Context.Ops = NULL;
    current->Context.Phase = DMABindingContextNone;
    SpinlockReleaseIrq(&current->Group->Access.Lock);
    MutexUnlock(&current->Group->Lock);

    if (preparing) {
        // Cancelling an open before it finishes publishing may be the last
        // active operation in the group. Use DMABindingEndOperation so any
        // service waiting to retry stop gets notified.
        DMABindingEndOperation(current);
    }
    ReleaseGlobalHandleChecked(current->ID, __func__);
}

// Hold group->Access.Lock. Checks whether a binding can admit an operation in
// the requested mode:
// - Start:          requires live binding, group, unit, open manager, live context.
// - Release:        also allowed after StopConfirmed/StopCleaned if manager is open;
//                   returns OS_EBUSY while Blocked or StopCleaning.
// - RegionStart:    returns OS_EBUSY while StopCleaning, OS_ECANCELLED if context
//                   not Live, otherwise requires live binding/group/unit.
// - RegionComplete: returns OS_EBUSY while StopCleaning, OS_ECANCELLED if context
//                   not Live, otherwise allowed even after block or manager close.
static oserr_t
__CheckOperationAllowedLocked(
    _In_ DMABinding_t*                binding,
    _In_ enum DMABindingOperationMode mode)
{
    DMARecoveryGroup_t* group = binding->Group;
    oserr_t             status;

    if (mode == DMABindingOperationRegionStart || mode == DMABindingOperationRegionComplete) {
        if (group->Access.State == DMARecoveryStopCleaning) {
            return OS_EBUSY;
        }
        if (binding->Context.Phase != DMABindingContextLive) {
            return OS_ECANCELLED;
        }
        if (mode == DMABindingOperationRegionComplete) {
            return OS_EOK;
        }
        return DMABindingCheckLiveLocked(binding);
    }

    status = DMABindingCheckLiveLocked(binding);
    if (mode == DMABindingOperationRelease && group->Access.State != DMARecoveryLive) {
        if (group->Access.State == DMARecoveryBlocked ||
            group->Access.State == DMARecoveryStopCleaning) {
            status = OS_EBUSY;
        } else {
            status = OS_EOK;
        }
    }

    if (group->Access.ManagerState == DMARecoveryManagerClosed) {
        status = OS_ECANCELLED;
    }

    if (status == OS_EOK && binding->Context.Phase != DMABindingContextLive) {
        status = OS_ECANCELLED;
    }
    return status;
}

oserr_t
DMABindingAdmitOperation(
    _In_        DMABinding_t*                  binding,
    _In_        enum DMABindingOperationMode   mode,
    _Out_Opt_   enum DMABindingStopState*      stopStateOut,
    _InOut_Opt_ enum DMABindingOperationCount* countState)
{
    DMARecoveryGroup_t* group = binding->Group;
    oserr_t             status;
    oserr_t             countStatus = OS_EOK;

    if (countState != NULL) {
        assert(*countState == DMABindingOperationCountIdle);
    }

    // Propagate any new IOMMU unit failures before taking Access.Lock because
    // blocking failed-unit groups takes mutexes and walks domains.
    status = DMARecoveryCheckFailures(binding->Manager);
    if (status != OS_EOK) {
        ERROR("DMABindingAdmitOperation: failure propagation for binding %u failed: %u", binding->ID, status);
    }

    SpinlockAcquireIrq(&group->Access.Lock);
    status = __CheckOperationAllowedLocked(binding, mode);
    if (status == OS_EOK) {
        countStatus = DMARecoveryAddOperationLocked(&group->Access);
        if (countStatus == OS_EOK) {
            if (countState != NULL) {
                *countState = DMABindingOperationCountActive;
            }
            if (stopStateOut != NULL) {
                bool confirmed = mode == DMABindingOperationRelease &&
                    (group->Access.State == DMARecoveryStopConfirmed ||
                     group->Access.State == DMARecoveryStopCleaned);
                *stopStateOut = confirmed ? DMABindingStopConfirmed : DMABindingStopNone;
            }
        }
        status = countStatus;
    }
    SpinlockReleaseIrq(&group->Access.Lock);

    if (countStatus != OS_EOK) {
        ERROR("DMABindingAdmitOperation: binding %u cannot count operation (mode %u): %u",
              binding->ID, (unsigned int)mode, countStatus);
    } else if (status != OS_EOK &&
               (mode == DMABindingOperationRegionStart || mode == DMABindingOperationRegionComplete)) {
        TRACE("DMABindingAdmitOperation: binding %u rejected region mode %u: %u",
              binding->ID, (unsigned int)mode, status);
    }
    return status;
}

oserr_t
DMABindingBeginOperation(
    _In_     DMABinding_t*              binding,
    _In_     enum DMABindingOperationMode mode,
    _Out_Opt_ enum DMABindingStopState* stopStateOut)
{
    if (mode != DMABindingOperationStart && mode != DMABindingOperationRelease) {
        ERROR("DMABindingBeginOperation: invalid mode %u for binding %u", (unsigned int)mode, binding->ID);
        return OS_EINVALPARAMS;
    }

    return DMABindingAdmitOperation(binding, mode, stopStateOut, NULL);
}

oserr_t
DMABindingCheckOperation(
    _In_ DMABinding_t* binding)
{
    oserr_t status;

    // Check for recent IOMMU failures before reading the fast spinlock state.
    status = DMARecoveryCheckFailures(binding->Manager);
    if (status != OS_EOK) {
        ERROR("DMABindingCheckOperation: failure propagation for binding %u failed: %u", binding->ID, status);
    }

    SpinlockAcquireIrq(&binding->Group->Access.Lock);
    status = DMABindingCheckLiveLocked(binding);
    SpinlockReleaseIrq(&binding->Group->Access.Lock);
    return status;
}

// Blocks the binding's recovery group and cancels all open SHM contexts in it.
void
DMABindingRevoke(
    _In_ DMABinding_t* binding)
{
    MutexLock(&binding->Manager->Lock);
    DMARecoveryBlockLocked(binding->Manager, binding->Group);
    MutexUnlock(&binding->Manager->Lock);
    DMARecoveryCancel(binding->Group);
    DMABindingBlockFailedUnits(binding->Manager);
}
