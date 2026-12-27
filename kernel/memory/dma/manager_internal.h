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
 * Internal DMA manager, attachment registry, event queue, and registration
 * declarations shared across files in kernel/memory/dma/.
 */

#ifndef __DMA_MANAGER_INTERNAL_H__
#define __DMA_MANAGER_INTERNAL_H__

#include <dma/attachment.h>
#include <ds/list.h>
#include <mutex.h>
#include <stdatomic.h>

DECL_STRUCT(DMAAttachment);
DECL_STRUCT(DMABinding);
DECL_STRUCT(DMARecoveryGroup);
DECL_STRUCT(DMARecoveryUpdate);
DECL_STRUCT(DMATranslatedDomain);
DECL_STRUCT(DMATranslatedAttachmentParameters);

// Lifecycle states for a DMA manager handle.
// Preparing: allocated and registered globally, waiting for DMAManagerPublish.
// Live:      open and accepting attachment, domain, and binding requests.
// Closed:    shutting down or closed. Refuses new requests and stops all groups.
enum DMAManagerState {
    DMAManagerPreparing,
    DMAManagerLive,
    DMAManagerClosed
};

/**
 * @brief Registered attachments, active recovery groups, and ID counters.
 * Hold manager->Lock before reading or changing any field.
 */
typedef struct DMAAttachmentRegistry {
    list_t   Attachments;
    list_t   Groups;
    uint32_t Count;
    uint64_t NextAttachmentID;
    uint64_t NextRecoveryGroupID;
    uint64_t NextBindingGeneration;
} DMAAttachmentRegistry_t;

/**
 * @brief Top-level DMA manager handle and registry.
 *
 * Lock protects State, the registry, domains, NextDomainID, and waiting events.
 * UpdateLock allows only one attachment, domain, or binding change at a time.
 * Closing the manager skips UpdateLock so a stuck user-space copy cannot block
 * handle cleanup. CheckedFailureSequence records the last completed IOMMU
 * failure scan and can be read without Lock.
 */
typedef struct DMAManager {
    uuid_t                  ID;
    uint64_t                OwnerSecurityID;
    enum DMAManagerState    State;
    Mutex_t                 Lock;
    Mutex_t                 UpdateLock;
    DMAAttachmentRegistry_t Registry;
    list_t                  PendingEvents;
    list_t                  Domains;
    uint32_t                DomainCount;
    uint64_t                NextDomainID;
    atomic_uint             CheckedFailureSequence;
} DMAManager_t;

// Whether an attachment's event record is currently linked in manager->PendingEvents.
enum DMAAttachmentEventQueueState {
    DMAAttachmentEventIdle = 0,
    DMAAttachmentEventQueued
};

/**
 * @brief Waiting event state for one attachment.
 *
 * Sequence bumps every time an event is queued or updated, and never resets
 * when read. Once it hits UINT64_MAX, the event stays queued permanently.
 * Hold manager->Lock to read or change any field.
 */
typedef struct DMAAttachmentEventState {
    element_t                         Link;
    OSDmaAttachmentEvent_t            Value;
    uint64_t                          Sequence;
    enum DMAAttachmentEventQueueState QueueState;
} DMAAttachmentEventState_t;

/**
 * @brief Active binding pointer and history of the last published bind request.
 *
 * Hold manager->Lock (plus UpdateLock when publishing).
 */
typedef struct DMAAttachmentBindingState {
    DMABinding_t* Current;
    uint64_t      OwnerSecurityID;
    uint64_t      RequestSecurityID;
    uint64_t      RequestId;
    uint64_t      Generation;
} DMAAttachmentBindingState_t;

// Whether a prepared attachment or binding registration creates a new object or
// replays an already published matching entry.
enum DMARegistrationMode {
    DMARegistrationRetry = 0,
    DMARegistrationCreate
};

/**
 * @brief Registered device DMA setup, recovery group, event, and binding state.
 */
typedef struct DMAAttachment {
    element_t                   Link;
    OSDmaAttachmentParameters_t Configuration;
    uint64_t                    ID;
    DMARecoveryGroup_t*         RecoveryGroup;
    DMATranslatedDomain_t*      Domain; // NULL for direct attachments.
    DMAAttachmentEventState_t   Event;
    DMAAttachmentBindingState_t Binding;
} DMAAttachment_t;

/**
 * @brief Prepared attachment registration waiting for its ID to copy to user space.
 *
 * UpdateLock stays held while this exists. CallDomain is non-NULL when
 * DMAManagerPrepareTranslatedAttachment began a domain call on behalf of this
 * registration; Publish and Cancel end that domain call after unlocking UpdateLock.
 */
typedef struct DMAAttachmentRegistration {
    DMAManager_t*            Manager;
    DMAAttachment_t*         Attachment;
    DMARecoveryUpdate_t*     RecoveryUpdate;
    DMATranslatedDomain_t*   CallDomain;
    enum DMARegistrationMode Mode;
} DMAAttachmentRegistration_t;

/**
 * @brief Drops the global registry's reference to an empty closed manager.
 *
 * Lock precondition: call with both manager->UpdateLock and manager->Lock
 * unlocked. Takes g_managerRegistryLock then manager->Lock.
 *
 * @param manager Closed manager whose attachment and domain counts may be zero.
 */
KERNELAPI void KERNELABI
DMAManagerDetachClosed(
    _In_ DMAManager_t* manager);

/**
 * @brief Checks whether the manager is currently accepting requests.
 *
 * Lock precondition: hold manager->Lock.
 *
 * @param manager Manager to inspect.
 * @return OS_EOK if Live, OS_EBUSY if Preparing, or OS_ECANCELLED if Closed.
 */
KERNELAPI oserr_t KERNELABI
DMAManagerCheckStateLocked(
    _In_ const DMAManager_t* manager);

/**
 * @brief Adds an event for an attachment or merges flags into its queued event.
 *
 * Lock precondition: hold manager->Lock.
 *
 * @param manager    Manager owning attachment.
 * @param attachment Target attachment record.
 * @param generation Binding generation associated with the event.
 * @param stopRound  Recovery-group stop round (0 while group is Live).
 * @param reasons    Bitmask of DMA_ATTACHMENT_* event reason flags.
 */
KERNELAPI void KERNELABI
DMAAttachmentQueueEventLocked(
    _In_ DMAManager_t*    manager,
    _In_ DMAAttachment_t* attachment,
    _In_ uint64_t         generation,
    _In_ uint64_t         stopRound,
    _In_ uint32_t         reasons);

/**
 * @brief Wakes watchers waiting on the manager handle because events are queued.
 *
 * Lock precondition: call with no manager or group lock held, while holding a
 * manager reference.
 *
 * @param manager Manager whose handle should be signalled.
 * @param caller  Function name written to the error log if signalling fails.
 */
KERNELAPI void KERNELABI
DMAManagerNotifyEvents(
    _In_ DMAManager_t* manager,
    _In_ const char*   caller);

/**
 * @brief Prepares an attachment for one device listed in a resolved translated domain.
 *
 * Lock precondition: call with UpdateLock and manager->Lock unlocked. Holds
 * UpdateLock on success until DMAManagerPublishAttachment or
 * DMAManagerCancelAttachment runs.
 *
 * @param manager         Live manager owning domain.
 * @param domain          Active domain kept alive by a domain call.
 * @param parameters      Per-device translated attachment settings.
 * @param registrationOut Receives the prepared registration on success.
 * @param attachmentOut   Receives the attachment ID on success.
 * @return OS_EOK on success, or a validation, domain, or memory error.
 */
KERNELAPI oserr_t KERNELABI
DMAManagerPrepareDomainAttachment(
    _In_  DMAManager_t*                                    manager,
    _In_  DMATranslatedDomain_t*                           domain,
    _In_  const struct DMATranslatedAttachmentParameters*  parameters,
    _Out_ DMAAttachmentRegistration_t**                    registrationOut,
    _Out_ OSDmaAttachmentId_t*                             attachmentOut);

#endif //!__DMA_MANAGER_INTERNAL_H__
