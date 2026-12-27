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
 * DMA device attachment registry. Validates direct and translated attachment
 * configurations, checks conflicts against registered domains, prepares and
 * publishes attachment updates with recovery-group merges, and removes unused
 * attachments.
 */

#include <assert.h>
#include <debug.h>
#include <dma/address.h>
#include <heap.h>
#include <string.h>

#include "domain_internal.h"
#include "manager_internal.h"
#include "recovery_internal.h"

static oserr_t
__ValidateAttachmentParameters(
    _In_ const OSDmaAttachmentParameters_t* parameters,
    _In_ bool                               translated)
{
    oserr_t status;

    if (parameters->Version != DMA_ATTACHMENT_VERSION || parameters->Reserved != 0) {
        WARNING("__ValidateAttachmentParameters: attachment for device %u rejected, bad version %u or reserved value %u",
                parameters->Device, parameters->Version, parameters->Reserved);
        return OS_EINVALPARAMS;
    }

    if (parameters->Device == UUID_INVALID || parameters->Host == UUID_INVALID) {
        WARNING("__ValidateAttachmentParameters: attachment rejected, invalid device %u or host %u",
                parameters->Device, parameters->Host);
        return OS_EINVALPARAMS;
    }

    if (parameters->RequesterGroup == 0 || parameters->ResetGroup == 0) {
        WARNING("__ValidateAttachmentParameters: attachment for device %u rejected, requester group %llu or reset group %llu is zero",
                parameters->Device, (unsigned long long)parameters->RequesterGroup,
                (unsigned long long)parameters->ResetGroup);
        return OS_EINVALPARAMS;
    }

    if (parameters->CachePolicy != SHMDeviceCacheNonCoherent &&
        parameters->CachePolicy != SHMDeviceCacheCoherent) {
        WARNING("__ValidateAttachmentParameters: attachment for device %u rejected, bad cache policy %u",
                parameters->Device, parameters->CachePolicy);
        return OS_EINVALPARAMS;
    }

    if (translated) {
        // A domain member uses the address space of its domain, so it has no
        // address ranges of its own.
        if (parameters->RangeCount != 0) {
            WARNING("__ValidateAttachmentParameters: attachment for domain device %u rejected, it lists %u ranges",
                    parameters->Device, parameters->RangeCount);
            return OS_EINVALPARAMS;
        }
    } else {
        status = DMAAddressRangesValidate(parameters->Ranges, parameters->RangeCount);
        if (status != OS_EOK) {
            WARNING("__ValidateAttachmentParameters: attachment for device %u rejected, %u ranges are invalid: %u",
                    parameters->Device, parameters->RangeCount, status);
            return status;
        }
    }

    for (uint32_t i = parameters->RangeCount; i < DMA_MAX_RANGES; i++) {
        if (parameters->Ranges[i].PhysicalBase != 0 ||
            parameters->Ranges[i].DeviceBase != 0 || parameters->Ranges[i].Length != 0) {
            WARNING("__ValidateAttachmentParameters: attachment for device %u rejected, unused range %u is not zero",
                    parameters->Device, i);
            return OS_EINVALPARAMS;
        }
    }
    return OS_EOK;
}

static bool
__SameAttachmentConfiguration(
    _In_ const OSDmaAttachmentParameters_t* first,
    _In_ const OSDmaAttachmentParameters_t* second)
{
    if (first->Device != second->Device || first->Host != second->Host) {
        return false;
    }

    if (first->RequesterGroup != second->RequesterGroup ||
        first->ResetGroup != second->ResetGroup) {
        return false;
    }

    if (first->AddressLimit != second->AddressLimit || first->CachePolicy != second->CachePolicy ||
        first->RangeCount != second->RangeCount) {
        return false;
    }

    // Version, Reserved, and trailing zeroed entries were checked earlier. Each
    // SHMDeviceRange has three uint64_t fields with no padding, so memcmp is safe.
    return memcmp(
        first->Ranges,
        second->Ranges,
        first->RangeCount * sizeof(struct SHMDeviceRange)
    ) == 0;
}

// Hold manager->Lock, and keep UpdateLock held while using the returned pointer
// so another update cannot remove it.
static DMAAttachment_t*
__FindAttachmentByDevice(
    _In_ DMAManager_t* manager,
    _In_ uuid_t        deviceID)
{
    DMAAttachment_t* attachment;

    foreach (node, &manager->Registry.Attachments) {
        attachment = node->value;
        if (attachment->Configuration.Device == deviceID) {
            return attachment;
        }
    }
    return NULL;
}

// Hold manager->Lock, and keep UpdateLock held while using the returned pointer.
static DMAAttachment_t*
__FindAttachmentByID(
    _In_ DMAManager_t* manager,
    _In_ uint64_t      attachmentID)
{
    foreach (node, &manager->Registry.Attachments) {
        DMAAttachment_t* attachment = node->value;
        if (attachment->ID == attachmentID) {
            return attachment;
        }
    }
    return NULL;
}

// Hold manager->Lock. Recheck events because new events can arrive while copying
// a prepared ID to user space. A NULL update means this is a retry and only
// needs the manager to be live.
static oserr_t
__CheckRecoveryUpdateLocked(
    _In_ DMAManager_t*        manager,
    _In_ DMARecoveryUpdate_t* update)
{
    oserr_t status;

    status = DMAManagerCheckStateLocked(manager);
    if (status != OS_EOK || update == NULL) {
        return status;
    }

    for (uint32_t i = 0; i < update->Count; i++) {
        DMAAttachment_t* attachment = update->Entries[i].Attachment;
        if (attachment->Event.Sequence == UINT64_MAX) {
            ERROR("__CheckRecoveryUpdateLocked: event sequence of attachment %llu in manager %u is exhausted",
                  (unsigned long long)attachment->ID, manager->ID);
            return OS_EOVERFLOW;
        }

        // A closed binding still blocks group changes until its last handle
        // reference drops. Keep checking the rest of the entries so a full
        // event counter still reports OS_EOVERFLOW even if an earlier entry was busy.
        if (attachment->Event.QueueState == DMAAttachmentEventQueued || attachment->Binding.Current != NULL) {
            status = OS_EBUSY;
        }

        if (attachment->RecoveryGroup != NULL) {
            DMARecoveryGroup_t* group = attachment->RecoveryGroup;

            MutexLock(&group->Lock);
            if (group->Access.State == DMARecoveryBlocked ||
                group->Access.State == DMARecoveryStopConfirmed ||
                group->Access.State == DMARecoveryStopCleaning ||
                group->Access.Operations != 0 || group->Stop.Phase != DMARecoveryStopIdle) {
                status = OS_EBUSY;
            }
            MutexUnlock(&group->Lock);
        }
    }
    return status;
}

// Hold manager->Lock and UpdateLock. Checks whether an attachment fits with
// registered domains. For a translated attachment, selected is the domain the
// device is joining. That domain must belong to this manager, be Ready and
// Connected, list the device, and sit on a healthy IOMMU unit.
//
// For a direct attachment, selected is NULL. A direct device cannot share a
// RequesterGroup or device ID with any domain, including a Closing domain whose
// cleanup failed, because Closing domains keep their IDs reserved until gone.
// Returns OS_EINVALPARAMS for a wrong manager or unlisted device, OS_EBUSY for
// a Closing/unconnected domain or reserved ID, or the unit failure from
// DMAAddressSpaceCheck.
static oserr_t
__CheckAttachmentDomainLocked(
    _In_ DMAManager_t*                      manager,
    _In_ DMATranslatedDomain_t*             selected,
    _In_ const OSDmaAttachmentParameters_t* parameters)
{
    oserr_t status;

    if (selected != NULL) {
        if (selected->Manager != manager) {
            ERROR("__CheckAttachmentDomainLocked: domain %p does not belong to manager %u, device %u",
                  (void*)selected, manager->ID, parameters->Device);
            return OS_EINVALPARAMS;
        }

        if (selected->State != DMATranslatedDomainReady ||
            selected->ConnectionState != DMAConnectionConnected) {
            WARNING("__CheckAttachmentDomainLocked: domain %p is not ready for device %u, state %u, connection %u",
                    (void*)selected, parameters->Device, (uint32_t)selected->State,
                    (uint32_t)selected->ConnectionState);
            return OS_EBUSY;
        }

        for (uint32_t i = 0; i < selected->DeviceCount; i++) {
            if (selected->Devices[i] == parameters->Device) {
                status = DMAAddressSpaceCheck(selected->AddressSpace);
                if (status != OS_EOK) {
                    WARNING("__CheckAttachmentDomainLocked: address space of domain %p is not usable for device %u: %u",
                            (void*)selected, parameters->Device, status);
                }
                return status;
            }
        }

        WARNING("__CheckAttachmentDomainLocked: device %u is not a member of domain %p", parameters->Device, (void*)selected);
        return OS_EINVALPARAMS;
    }
    foreach (node, &manager->Domains) {
        DMATranslatedDomain_t* domain = node->value;

        if (domain->RequesterGroup == parameters->RequesterGroup) {
            WARNING("__CheckAttachmentDomainLocked: direct device %u cannot use requester group %llu, domain %p holds it",
                    parameters->Device, (unsigned long long)parameters->RequesterGroup,
                    (void*)domain);
            return OS_EBUSY;
        }

        for (uint32_t i = 0; i < domain->DeviceCount; i++) {
            if (domain->Devices[i] == parameters->Device) {
                WARNING("__CheckAttachmentDomainLocked: direct device %u is already listed in domain %p",
                        parameters->Device, (void*)domain);
                return OS_EBUSY;
            }
        }
    }
    return OS_EOK;
}

// Hold manager->Lock and UpdateLock. Publishing an attachment can merge
// recovery groups, putting direct devices and domain devices that share a
// requester or reset key into one group. Check the address space of every
// involved domain right before swapping groups so a healthy group never joins
// a failed unit unnoticed.
//
// Removal checks the recovery group's gate instead of domain health, so a
// domain on a failed unit can still lose its attachments and be destroyed once
// cleanup finishes.
static oserr_t
__CheckAttachmentPublicationLocked(
    _In_ DMAAttachmentRegistration_t* prepared)
{
    DMARecoveryUpdate_t* update = prepared->RecoveryUpdate;
    oserr_t              status;

    for (uint32_t i = 0; update != NULL && i < update->Count; i++) {
        DMATranslatedDomain_t* domain = update->Entries[i].Attachment->Domain;

        if (domain != NULL) {
            status = DMAAddressSpaceCheck(domain->AddressSpace);
            if (status != OS_EOK) {
                WARNING("__CheckAttachmentPublicationLocked: address space of domain %p is not usable for a group merge: %u",
                        (void*)domain, status);
                return status;
            }
        }
    }

    return __CheckAttachmentDomainLocked(
        prepared->Manager,
        prepared->Attachment->Domain,
        &prepared->Attachment->Configuration
    );
}

// Call without manager->Lock held (UpdateLock may be held). Scans the
// manager's domains and blocks and cancels any recovery group tied to a failed
// IOMMU unit. Errors are only logged so the caller still receives the result of
// its own attachment step. Blocked groups and queued events stay in place so a
// later call can retry.
static void
__BlockFailedUnitGroupsForAttachment(
    _In_ DMAManager_t* manager)
{
    oserr_t status = DMARecoveryBlockFailedUnits(manager);

    if (status != OS_EOK) {
        ERROR("__BlockFailedUnitGroupsForAttachment: failure propagation for manager %u failed: %u", manager->ID, status);
    }
}

// Hold manager->Lock and UpdateLock. Retrying an identical setup needs neither
// a free registry slot nor a new attachment ID. The domain is NULL for a direct
// attachment. A retry must name the same domain as the existing attachment.
static oserr_t
__PrepareAttachmentRequestLocked(
    _In_    DMAManager_t*                      manager,
    _In_    DMATranslatedDomain_t*             domain,
    _In_    const OSDmaAttachmentParameters_t* parameters,
    _InOut_ DMAAttachmentRegistration_t*       registration,
    _Out_   uint64_t*                          attachmentIDOut)
{
    DMAAttachment_t* existing;
    oserr_t          status;

    status = DMAManagerCheckStateLocked(manager);
    if (status != OS_EOK) {
        WARNING("__PrepareAttachmentRequestLocked: manager %u is not accepting attachments for device %u: %u",
                manager->ID, parameters->Device, status);
        return status;
    }

    status = __CheckAttachmentDomainLocked(manager, domain, parameters);
    if (status != OS_EOK) {
        return status;
    }

    existing = __FindAttachmentByDevice(manager, parameters->Device);
    if (existing != NULL) {
        if (existing->Domain != domain ||
            !__SameAttachmentConfiguration(&existing->Configuration, parameters)) {
            WARNING("__PrepareAttachmentRequestLocked: device %u is already attached as attachment %llu with another setup",
                    parameters->Device, (unsigned long long)existing->ID);
            return OS_EBUSY;
        }

        registration->Attachment = existing;
        *attachmentIDOut = existing->ID;
        return OS_EOK;
    }

    if (manager->Registry.Count == DMA_MANAGER_MAX_ATTACHMENTS) {
        ERROR("__PrepareAttachmentRequestLocked: manager %u has no free attachment slots for device %u",
              manager->ID, parameters->Device);
        return OS_ENOTSUPPORTED;
    }

    if (manager->Registry.NextAttachmentID == UINT64_MAX) {
        ERROR("__PrepareAttachmentRequestLocked: manager %u has run out of attachment IDs", manager->ID);
        return OS_EOVERFLOW;
    }

    registration->Mode = DMARegistrationCreate;
    *attachmentIDOut = manager->Registry.NextAttachmentID++;
    return OS_EOK;
}

// Allocate a new attachment record and work out which recovery groups it will
// join or merge. Nothing is published yet, so cancelling the registration
// frees everything made here.
static oserr_t
__CreateAttachmentRecord(
    _In_    DMAManager_t*                      manager,
    _In_    DMATranslatedDomain_t*             domain,
    _In_    const OSDmaAttachmentParameters_t* parameters,
    _In_    uint64_t                           attachmentID,
    _InOut_ DMAAttachmentRegistration_t*       registration)
{
    DMAAttachment_t* attachment;
    oserr_t          status;

    attachment = kmalloc(sizeof(DMAAttachment_t));
    if (attachment == NULL) {
        ERROR("__CreateAttachmentRecord: failed to allocate attachment %llu for device %u",
              (unsigned long long)attachmentID, parameters->Device);
        return OS_EOOM;
    }

    memset(attachment, 0, sizeof(DMAAttachment_t));
    ELEMENT_INIT(&attachment->Link, 0, attachment);
    ELEMENT_INIT(&attachment->Event.Link, 0, attachment);
    attachment->ID = attachmentID;
    attachment->Configuration = *parameters;
    attachment->Domain = domain;
    registration->Attachment = attachment;

    status = DMARecoveryPrepareRegistration(
        manager,
        attachment,
        &registration->RecoveryUpdate
    );
    if (status != OS_EOK) {
        ERROR("__CreateAttachmentRecord: DMARecoveryPrepareRegistration for attachment %llu, device %u failed: %u",
              (unsigned long long)attachmentID, parameters->Device, status);
    }
    return status;
}

// Prepare a new or retried attachment, with or without a domain. The order of
// the steps matters:
// 1. Take UpdateLock, so only one attachment change runs at a time, then check
//    that the manager can still accept attachments.
// 2. Validate the parameters and allocate the registration. Nothing is visible
//    to other callers yet.
// 3. Under Lock, decide whether this is a retry of an existing attachment or a
//    new one, and reserve the attachment ID for a new one.
// 4. Outside Lock, allocate the attachment record and work out its recovery
//    group changes. This may allocate memory, which is why Lock is not held.
// 5. Under Lock again, check that the recovery groups and the domain are still
//    valid, because Lock was dropped in step 4.
// On success UpdateLock stays held until the caller publishes or cancels. On
// failure everything made here is freed and UpdateLock is released.
static oserr_t
__PrepareAttachment(
    _In_  DMAManager_t*                      manager,
    _In_  DMATranslatedDomain_t*             domain,
    _In_  const OSDmaAttachmentParameters_t* parameters,
    _Out_ DMAAttachmentRegistration_t**      registrationOut,
    _Out_ OSDmaAttachmentId_t*               attachmentOut)
{
    DMAAttachmentRegistration_t* registration;
    uint64_t                     attachmentID;
    oserr_t                      status;

    // The syscall already checked the handle, but the manager can close without
    // waiting for UpdateLock. Recheck the state before validating parameters.
    MutexLock(&manager->UpdateLock);
    MutexLock(&manager->Lock);
    status = DMAManagerCheckStateLocked(manager);
    MutexUnlock(&manager->Lock);
    if (status != OS_EOK) {
        WARNING("__PrepareAttachment: manager %u is not accepting attachments for device %u: %u",
                manager->ID, parameters->Device, status);
        goto unlock;
    }

    status = __ValidateAttachmentParameters(parameters, domain != NULL);
    if (status != OS_EOK) {
        goto unlock;
    }

    registration = kmalloc(sizeof(DMAAttachmentRegistration_t));
    if (registration == NULL) {
        ERROR("__PrepareAttachment: failed to allocate a registration for device %u in manager %u",
              parameters->Device, manager->ID);
        status = OS_EOOM;
        goto unlock;
    }

    memset(registration, 0, sizeof(DMAAttachmentRegistration_t));
    registration->Manager = manager;

    MutexLock(&manager->Lock);
    status = __PrepareAttachmentRequestLocked(
        manager,
        domain,
        parameters,
        registration,
        &attachmentID
    );
    MutexUnlock(&manager->Lock);
    if (status != OS_EOK) {
        goto cancel;
    }

    if (registration->Mode == DMARegistrationCreate) {
        status = __CreateAttachmentRecord(
            manager,
            domain,
            parameters,
            attachmentID,
            registration
        );
        if (status != OS_EOK) {
            goto cancel;
        }
    }

    MutexLock(&manager->Lock);
    status = __CheckRecoveryUpdateLocked(
        manager,
        registration->RecoveryUpdate
    );
    if (status != OS_EOK) {
        WARNING("__PrepareAttachment: recovery groups for device %u in manager %u changed during prepare: %u",
                parameters->Device, manager->ID, status);
        MutexUnlock(&manager->Lock);
        goto cancel;
    }

    status = __CheckAttachmentDomainLocked(manager, domain, parameters);
    MutexUnlock(&manager->Lock);
    if (status != OS_EOK) {
        goto cancel;
    }

    TRACE("__PrepareAttachment: attachment %llu prepared for device %u in manager %u",
          (unsigned long long)attachmentID, parameters->Device, manager->ID);
    *attachmentOut = (OSDmaAttachmentId_t) {
        .Value = attachmentID
    };
    *registrationOut = registration;
    return OS_EOK;

cancel:
    DMAManagerCancelAttachment(&registration);
    return status;

unlock:
    MutexUnlock(&manager->UpdateLock);
    __BlockFailedUnitGroupsForAttachment(manager);
    return status;
}

oserr_t
DMAManagerPrepareAttachment(
    _In_  DMAManager_t*                      manager,
    _In_  const OSDmaAttachmentParameters_t* parameters,
    _Out_ DMAAttachmentRegistration_t**      registrationOut,
    _Out_ OSDmaAttachmentId_t*               attachmentOut)
{
    return __PrepareAttachment(manager, NULL, parameters, registrationOut, attachmentOut);
}

oserr_t
DMAManagerPrepareDomainAttachment(
    _In_  DMAManager_t*                              manager,
    _In_  DMATranslatedDomain_t*                     domain,
    _In_  const DMATranslatedAttachmentParameters_t* parameters,
    _Out_ DMAAttachmentRegistration_t**              registrationOut,
    _Out_ OSDmaAttachmentId_t*                       attachmentOut)
{
    OSDmaAttachmentParameters_t configuration;
    uint64_t                    addressLimit;

    if (manager == NULL || domain == NULL || parameters == NULL ||
        registrationOut == NULL || attachmentOut == NULL) {
        WARNING("DMAManagerPrepareDomainAttachment: invalid translated attachment request, manager %p domain %p parameters %p",
                (void*)manager, (void*)domain, (void*)parameters);
        return OS_EINVALPARAMS;
    }

    // The domain's limit already includes the limits of the routes and the
    // IOMMU unit. The caller never sees that value, so a device limit above it
    // is not an error. The attachment keeps the lower of the two limits.
    addressLimit = parameters->AddressLimit;
    if (domain->AddressLimit < addressLimit) {
        addressLimit = domain->AddressLimit;
    }

    // The fields read here never change after the domain is created, and the
    // caller keeps the domain pointer valid. The domain state, its member count
    // and the health of its unit can change, so those are checked later inside
    // the transaction.
    configuration = (OSDmaAttachmentParameters_t) {
        .Version = DMA_ATTACHMENT_VERSION,
        .Device = parameters->Device,
        .Host = domain->Host,
        .RequesterGroup = domain->RequesterGroup,
        .ResetGroup = parameters->ResetGroup,
        .AddressLimit = addressLimit,
        .CachePolicy = domain->CachePolicy
    };

    return __PrepareAttachment(
        manager,
        domain,
        &configuration,
        registrationOut,
        attachmentOut
    );
}

oserr_t
DMAManagerPrepareTranslatedAttachment(
    _In_  DMAManager_t*                                manager,
    _In_  const OSDmaTranslatedAttachmentParameters_t* parameters,
    _Out_ DMAAttachmentRegistration_t**                registrationOut,
    _Out_ OSDmaAttachmentId_t*                         attachmentOut)
{
    DMATranslatedDomain_t*              domain = NULL;
    DMATranslatedAttachmentParameters_t member;
    oserr_t                             status;
    oserr_t                             endStatus;

    if (manager == NULL || parameters == NULL ||
        registrationOut == NULL || attachmentOut == NULL) {
        WARNING("DMAManagerPrepareTranslatedAttachment: invalid arguments manager %p parameters %p",
                (void*)manager, (const void*)parameters);
        return OS_EINVALPARAMS;
    }

    if (parameters->Version != DMA_ATTACHMENT_VERSION) {
        ERROR("DMAManagerPrepareTranslatedAttachment: version %u is not supported", parameters->Version);
        return OS_EINVALPARAMS;
    }

    // Keep the domain marked busy across prepare, user copy, and publish/cancel
    // so the domain pointer stays valid until the registration finishes.
    status = DMATranslatedDomainBeginCall(manager, parameters->Domain.Value, &domain);
    if (status != OS_EOK) {
        ERROR("DMAManagerPrepareTranslatedAttachment: DMATranslatedDomainBeginCall domain %llu failed: %u",
              (unsigned long long)parameters->Domain.Value, status);
        return status;
    }

    member = (DMATranslatedAttachmentParameters_t) {
        .Device = parameters->Device,
        .ResetGroup = parameters->ResetGroup,
        .AddressLimit = parameters->AddressLimit
    };
    status = DMAManagerPrepareDomainAttachment(
        manager,
        domain,
        &member,
        registrationOut,
        attachmentOut
    );
    if (status != OS_EOK) {
        ERROR("DMAManagerPrepareTranslatedAttachment: DMAManagerPrepareDomainAttachment device %u, domain %llu failed: %u",
              parameters->Device, (unsigned long long)parameters->Domain.Value, status);
        endStatus = DMATranslatedDomainEndCall(domain);
        if (endStatus != OS_EOK) {
            ERROR("DMAManagerPrepareTranslatedAttachment: DMATranslatedDomainEndCall domain %llu failed: %u",
                  (unsigned long long)parameters->Domain.Value, endStatus);
        }
        return status;
    }

    (*registrationOut)->CallDomain = domain;
    return OS_EOK;
}

oserr_t
DMAManagerPublishAttachment(
    _InOut_ DMAAttachmentRegistration_t** registration)
{
    DMAAttachmentRegistration_t* prepared = *registration;
    DMAManager_t*                manager = prepared->Manager;
    DMATranslatedDomain_t*       callDomain;
    oserr_t                      status;

    MutexLock(&manager->Lock);
    status = __CheckRecoveryUpdateLocked(manager, prepared->RecoveryUpdate);
    if (status != OS_EOK) {
        ERROR("DMAManagerPublishAttachment: __CheckRecoveryUpdateLocked for manager %u failed: %u",
              manager->ID, status);
        MutexUnlock(&manager->Lock);
        __BlockFailedUnitGroupsForAttachment(manager);
        return status;
    }

    status = __CheckAttachmentPublicationLocked(prepared);
    if (status != OS_EOK) {
        ERROR("DMAManagerPublishAttachment: __CheckAttachmentPublicationLocked for manager %u failed: %u",
              manager->ID, status);
        MutexUnlock(&manager->Lock);
        __BlockFailedUnitGroupsForAttachment(manager);
        return status;
    }

    if (prepared->Mode == DMARegistrationCreate) {
        // The ID copied cleanly and the manager is still live. Swap the new
        // recovery groups and attachment into the registry together under Lock
        // so readers never see a half-updated state.
        DMARecoveryApplyUpdate(prepared->RecoveryUpdate);
        list_append(&manager->Registry.Attachments, &prepared->Attachment->Link);
        manager->Registry.Count++;
        // The member count blocks domain destruction while devices are attached.
        if (prepared->Attachment->Domain != NULL) {
            prepared->Attachment->Domain->Members++;
        }
    }
    MutexUnlock(&manager->Lock);

    TRACE("DMAManagerPublishAttachment: attachment %llu published in manager %u",
          (unsigned long long)prepared->Attachment->ID, manager->ID);
    callDomain = prepared->CallDomain;
    DMARecoveryDiscardUpdate(&prepared->RecoveryUpdate);
    kfree(prepared);
    *registration = NULL;
    MutexUnlock(&manager->UpdateLock);
    __BlockFailedUnitGroupsForAttachment(manager);

    if (callDomain != NULL) {
        status = DMATranslatedDomainEndCall(callDomain);
        if (status != OS_EOK) {
            ERROR("DMAManagerPublishAttachment: DMATranslatedDomainEndCall domain %llu failed: %u",
                  (unsigned long long)callDomain->ID, status);
            return status;
        }
    }
    return OS_EOK;
}

void
DMAManagerCancelAttachment(
    _InOut_ DMAAttachmentRegistration_t** registration)
{
    DMAAttachmentRegistration_t* prepared = *registration;
    DMAManager_t*                manager;
    DMATranslatedDomain_t*       callDomain;
    oserr_t                      endStatus;

    if (prepared == NULL) {
        return;
    }

    manager = prepared->Manager;
    callDomain = prepared->CallDomain;
    DMARecoveryDiscardUpdate(&prepared->RecoveryUpdate);
    if (prepared->Mode == DMARegistrationCreate && prepared->Attachment != NULL) {
        kfree(prepared->Attachment);
    }
    kfree(prepared);

    *registration = NULL;
    MutexUnlock(&manager->UpdateLock);
    __BlockFailedUnitGroupsForAttachment(manager);

    if (callDomain != NULL) {
        endStatus = DMATranslatedDomainEndCall(callDomain);
        if (endStatus != OS_EOK) {
            ERROR("DMAManagerCancelAttachment: DMATranslatedDomainEndCall domain %llu failed: %u",
                  (unsigned long long)callDomain->ID, endStatus);
        }
    }
}

oserr_t
DMAManagerRemoveAttachment(
    _In_ DMAManager_t* manager,
    _In_ uint64_t      attachmentID)
{
    DMARecoveryUpdate_t* update = NULL;
    DMAAttachment_t*     removedAttachment;
    oserr_t              status;

    // Removal runs in three steps:
    // 1. Under UpdateLock and Lock, find the attachment while the manager is live.
    // 2. Drop Lock and compute the updated recovery groups (allocates memory).
    // 3. Re-acquire Lock, confirm no queued events, bindings, or active
    //    operations appeared during step 2, then swap the groups and unlink.
    if (attachmentID == 0) {
        WARNING("DMAManagerRemoveAttachment: invalid attachment ID 0 for manager %u", manager->ID);
        return OS_EINVALPARAMS;
    }

    MutexLock(&manager->UpdateLock);
    MutexLock(&manager->Lock);
    status = DMAManagerCheckStateLocked(manager);
    if (status != OS_EOK) {
        WARNING("DMAManagerRemoveAttachment: manager %u is not accepting requests: %u",
              manager->ID, status);
        goto unlock_registry;
    }

    removedAttachment = __FindAttachmentByID(manager, attachmentID);
    if (removedAttachment == NULL) {
        WARNING("DMAManagerRemoveAttachment: attachment %llu not found for manager %u",
              (unsigned long long)attachmentID, manager->ID);
        status = OS_ENOENT;
        goto unlock_registry;
    }
    MutexUnlock(&manager->Lock);

    status = DMARecoveryPrepareRemoval(manager, removedAttachment, &update);
    if (status != OS_EOK) {
        ERROR("DMAManagerRemoveAttachment: DMARecoveryPrepareRemoval for manager %u failed: %u",
              manager->ID, status);
        goto unlock;
    }

    MutexLock(&manager->Lock);
    status = __CheckRecoveryUpdateLocked(manager, update);
    if (status != OS_EOK) {
        ERROR("DMAManagerRemoveAttachment: __CheckRecoveryUpdateLocked for manager %u failed: %u",
              manager->ID, status);
        goto unlock_registry;
    }

    DMARecoveryApplyUpdate(update);
    list_remove(&manager->Registry.Attachments, &removedAttachment->Link);
    manager->Registry.Count--;
    // Pairs with the increment made when the attachment was published.
    if (removedAttachment->Domain != NULL) {
        assert(removedAttachment->Domain->Members != 0);
        removedAttachment->Domain->Members--;
    }
    MutexUnlock(&manager->Lock);
    TRACE("DMAManagerRemoveAttachment: attachment %llu removed from manager %u",
          (unsigned long long)attachmentID, manager->ID);
    kfree(removedAttachment);
    goto discard;

unlock_registry:
    MutexUnlock(&manager->Lock);

discard:
    DMARecoveryDiscardUpdate(&update);

unlock:
    MutexUnlock(&manager->UpdateLock);
    return status;
}
