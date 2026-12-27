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
 * System calls for translated DMA domains. Copies user-space arguments,
 * references the DMA manager, and delegates domain creation, destruction,
 * and translated attachment registration to <dma/domain.h>.
 */

//#define __TRACE

#include <debug.h>
#include <dma/attachment.h>
#include <dma/domain.h>
#include <heap.h>
#include <memoryspace.h>

oserr_t
ScDmaDomainCreate(
    _In_  uuid_t                         managerID,
    _In_  const OSDmaDomainParameters_t* userParameters,
    _Out_ OSDmaDomainId_t*               domainOut)
{
    DMAManager_t*            manager = NULL;
    DMADomainRegistration_t* registration = NULL;
    OSDmaDomainParameters_t* parameters = NULL;
    OSDmaDomainId_t          id = { 0 };
    oserr_t                  status;
    TRACE("ScDmaDomainCreate(manager=%u)", managerID);

    status = DMAManagerReference(managerID, &manager);
    if (status != OS_EOK) {
        ERROR("ScDmaDomainCreate: DMAManagerReference manager %u failed: %u", managerID, status);
        return status;
    }

    // OSDmaDomainParameters_t holds up to 32 requesters and 32 PCI windows,
    // which is too large for the kernel stack.
    parameters = kmalloc(sizeof(OSDmaDomainParameters_t));
    if (parameters == NULL) {
        ERROR("ScDmaDomainCreate: allocating %u bytes for manager %u failed",
              (unsigned int)sizeof(OSDmaDomainParameters_t), managerID);
        status = OS_EOOM;
        goto exit;
    }

    status = MemorySpaceCopyFromUser(parameters, userParameters, sizeof(*parameters));
    if (status != OS_EOK) {
        ERROR("ScDmaDomainCreate: MemorySpaceCopyFromUser parameters for manager %u failed: %u",
              managerID, status);
        goto exit;
    }

    status = DMAManagerPrepareDomain(manager, parameters, &registration, &id);
    if (status != OS_EOK) {
        goto exit;
    }

    status = MemorySpaceCopyToUser(domainOut, &id, sizeof(id));
    if (status != OS_EOK) {
        ERROR("ScDmaDomainCreate: MemorySpaceCopyToUser domain %llu failed: %u",
              (unsigned long long)id.Value, status);
        DMAManagerCancelDomain(&registration);
        goto exit;
    }

    status = DMAManagerPublishDomain(&registration);
    if (status != OS_EOK) {
        ERROR("ScDmaDomainCreate: DMAManagerPublishDomain domain %llu failed: %u",
              (unsigned long long)id.Value, status);
    }

exit:
    kfree(parameters);
    DMAManagerRelease(&manager);
    return status;
}

oserr_t
ScDmaDomainDestroy(
    _In_ uuid_t                 managerID,
    _In_ const OSDmaDomainId_t* userDomain)
{
    DMAManager_t*   manager = NULL;
    OSDmaDomainId_t id;
    oserr_t         status;
    TRACE("ScDmaDomainDestroy(manager=%u)", managerID);

    status = DMAManagerReference(managerID, &manager);
    if (status != OS_EOK) {
        ERROR("ScDmaDomainDestroy: DMAManagerReference manager %u failed: %u", managerID, status);
        return status;
    }

    // Keep all 64-bit inputs in copied structures on every syscall ABI.
    status = MemorySpaceCopyFromUser(&id, userDomain, sizeof(id));
    if (status != OS_EOK) {
        ERROR("ScDmaDomainDestroy: MemorySpaceCopyFromUser domain for manager %u failed: %u",
              managerID, status);
        goto exit;
    }

    status = DMAManagerDestroyDomain(manager, id.Value);

exit:
    DMAManagerRelease(&manager);
    return status;
}

oserr_t
ScDmaAttachmentRegisterTranslated(
    _In_  uuid_t                                       managerID,
    _In_  const OSDmaTranslatedAttachmentParameters_t* userParameters,
    _Out_ OSDmaAttachmentId_t*                         attachmentOut)
{
    DMAManager_t*                         manager = NULL;
    DMAAttachmentRegistration_t*          registration = NULL;
    OSDmaTranslatedAttachmentParameters_t parameters;
    OSDmaAttachmentId_t                   attachment;
    oserr_t                               status;
    TRACE("ScDmaAttachmentRegisterTranslated(manager=%u)", managerID);

    status = DMAManagerReference(managerID, &manager);
    if (status != OS_EOK) {
        ERROR("ScDmaAttachmentRegisterTranslated: DMAManagerReference manager %u failed: %u",
              managerID, status);
        return status;
    }

    status = MemorySpaceCopyFromUser(&parameters, userParameters, sizeof(parameters));
    if (status != OS_EOK) {
        ERROR("ScDmaAttachmentRegisterTranslated: MemorySpaceCopyFromUser parameters for manager %u failed: %u",
              managerID, status);
        goto exit;
    }

    status = DMAManagerPrepareTranslatedAttachment(manager, &parameters, &registration, &attachment);
    if (status != OS_EOK) {
        ERROR("ScDmaAttachmentRegisterTranslated: DMAManagerPrepareTranslatedAttachment device %u, domain %llu failed: %u",
              parameters.Device, (unsigned long long)parameters.Domain.Value, status);
        goto exit;
    }

    // As for direct attachments, UpdateLock stays held while the ID is copied
    // out, and publication only happens after the copy succeeded.
    status = MemorySpaceCopyToUser(attachmentOut, &attachment, sizeof(attachment));
    if (status != OS_EOK) {
        ERROR("ScDmaAttachmentRegisterTranslated: MemorySpaceCopyToUser attachment %llu failed: %u",
              (unsigned long long)attachment.Value, status);
        DMAManagerCancelAttachment(&registration);
        goto exit;
    }

    status = DMAManagerPublishAttachment(&registration);
    if (status != OS_EOK) {
        ERROR("ScDmaAttachmentRegisterTranslated: DMAManagerPublishAttachment attachment %llu failed: %u",
              (unsigned long long)attachment.Value, status);
        DMAManagerCancelAttachment(&registration);
    }

exit:
    DMAManagerRelease(&manager);
    return status;
}
