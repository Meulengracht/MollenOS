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
 * System calls for translated DMA domains (docs/iommu-patch-4b.md, B4). The
 * device manager creates a domain, registers its devices into it and
 * destroys it. These calls are not implemented yet and return
 * OS_ENOTSUPPORTED.
 */

//#define __TRACE

#include <debug.h>
#include <dma/attachment.h>

oserr_t
ScDmaDomainCreate(
    _In_  uuid_t                         managerID,
    _In_  const OSDmaDomainParameters_t* userParameters,
    _Out_ OSDmaDomainId_t*               domainOut)
{
    _CRT_UNUSED(userParameters);
    _CRT_UNUSED(domainOut);

    WARNING("ScDmaDomainCreate: translated DMA domains are not supported yet (manager %u)", managerID);
    return OS_ENOTSUPPORTED;
}

oserr_t
ScDmaDomainDestroy(
    _In_ uuid_t                 managerID,
    _In_ const OSDmaDomainId_t* userDomain)
{
    _CRT_UNUSED(userDomain);

    WARNING("ScDmaDomainDestroy: translated DMA domains are not supported yet (manager %u)", managerID);
    return OS_ENOTSUPPORTED;
}

oserr_t
ScDmaAttachmentRegisterTranslated(
    _In_  uuid_t                                       managerID,
    _In_  const OSDmaTranslatedAttachmentParameters_t* userParameters,
    _Out_ OSDmaAttachmentId_t*                         attachmentOut)
{
    _CRT_UNUSED(userParameters);
    _CRT_UNUSED(attachmentOut);

    WARNING("ScDmaAttachmentRegisterTranslated: translated DMA domains are not supported yet (manager %u)",
            managerID);
    return OS_ENOTSUPPORTED;
}
