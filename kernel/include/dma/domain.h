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
 * Public translated DMA domain management interface for system calls.
 * Creates, publishes, cancels, and destroys translated domains, and prepares
 * translated member attachments by domain ID.
 */

#ifndef __DMA_PUBLIC_DOMAIN_H__
#define __DMA_PUBLIC_DOMAIN_H__

#include <dma/attachment.h>
#include <os/types/dma_attachment.h>

DECL_STRUCT(DMADomainRegistration);

/**
 * @brief Validates a domain request, resolves IOMMU routes, builds the domain, and connects it.
 *
 * Waits for boot-time IOMMU unit startup, resolves every requester to one
 * IOMMU unit and its hardware ID, maps interrupt doorbells and firmware
 * reserved memory, and connects the hardware IDs to the domain's address
 * space. The domain stays marked busy until DMAManagerPublishDomain or
 * DMAManagerCancelDomain runs so the caller can copy the domain ID to user
 * space before other system calls can reach the domain.
 *
 * @param manager         Live DMA manager referenced by the caller.
 * @param parameters      Copied create request with requesters, devices, and PCI windows.
 * @param registrationOut Receives the prepared domain registration on success.
 * @param domainOut       Receives the new domain ID on success.
 * @return OS_EOK on success, or a validation, route, layout, memory, or
 *         hardware error. Failure leaves both outputs unchanged and cleans up
 *         any partial domain state.
 */
KERNELAPI oserr_t KERNELABI
DMAManagerPrepareDomain(
    _In_  DMAManager_t*                  manager,
    _In_  const OSDmaDomainParameters_t* parameters,
    _Out_ DMADomainRegistration_t**      registrationOut,
    _Out_ OSDmaDomainId_t*               domainOut);

/**
 * @brief Completes domain creation after copying the domain ID to user space.
 *
 * Releases the domain's call lock so other system calls can attach devices or
 * destroy the domain, logs the created domain, and frees the registration.
 *
 * @param registration Prepared registration from DMAManagerPrepareDomain.
 *                     Cleared to NULL on return.
 * @return OS_EOK on success, or an error ending the domain call.
 */
KERNELAPI oserr_t KERNELABI
DMAManagerPublishDomain(
    _InOut_ DMADomainRegistration_t** registration);

/**
 * @brief Discards a prepared domain whose ID could not be copied to user space.
 *
 * Destroys the created domain and frees the registration. If hardware cleanup
 * fails, the domain stays registered and busy until reboot so no other call
 * can reach it.
 *
 * @param registration Prepared registration to cancel. Cleared to NULL. Does nothing if NULL.
 */
KERNELAPI void KERNELABI
DMAManagerCancelDomain(
    _InOut_Opt_ DMADomainRegistration_t** registration);

/**
 * @brief Destroys a translated domain identified by domainID.
 *
 * Marks the domain busy for this call, disconnects hardware IDs, releases
 * doorbell and firmware mappings, and destroys the address space. If cleanup
 * fails, the call mark is released so the caller can retry with the same ID.
 *
 * @param manager  Live DMA manager referenced by the caller.
 * @param domainID Nonzero domain ID returned by DMAManagerPrepareDomain.
 * @return OS_EOK on success, OS_ENOENT if unknown, OS_EBUSY if active members
 *         or another call use the domain, or a cleanup error.
 */
KERNELAPI oserr_t KERNELABI
DMAManagerDestroyDomain(
    _In_ DMAManager_t* manager,
    _In_ uint64_t      domainID);

/**
 * @brief Prepares a translated member attachment for a domain identified by ID.
 *
 * Begins a call on the target domain so it stays valid until the returned
 * registration is published with DMAManagerPublishAttachment or cancelled with
 * DMAManagerCancelAttachment. Both publish and cancel end the domain call
 * after releasing UpdateLock.
 *
 * @param manager         Live DMA manager referenced by the caller.
 * @param parameters      Copied translated attachment parameters.
 * @param registrationOut Receives the prepared attachment registration on success.
 * @param attachmentOut   Receives the attachment ID on success.
 * @return OS_EOK on success, or a validation, domain lookup, or attachment error.
 */
KERNELAPI oserr_t KERNELABI
DMAManagerPrepareTranslatedAttachment(
    _In_  DMAManager_t*                                manager,
    _In_  const OSDmaTranslatedAttachmentParameters_t* parameters,
    _Out_ DMAAttachmentRegistration_t**                registrationOut,
    _Out_ OSDmaAttachmentId_t*                         attachmentOut);

#endif //!__DMA_PUBLIC_DOMAIN_H__
