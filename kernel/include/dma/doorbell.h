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
 * Interrupt doorbells in translated DMA domains, as the interrupt code sees
 * them. A PCI function sends a message interrupt as a DMA write to the
 * doorbell register of an interrupt controller. When an IOMMU translates the
 * function's DMA, that write goes through the function's DMA domain, which
 * maps the doorbell page at a device address of its own
 * (DMATranslatedDomainMapDoorbells in memory/dma/domain.c). The function must
 * then be programmed with that device address instead of the physical one.
 */

#ifndef __DMA_DOORBELL_H__
#define __DMA_DOORBELL_H__

#include <os/osdefs.h>

/**
 * @brief Finds the device address of a doorbell page in the DMA domain of one PCI function.
 *
 * The domain is the one whose IOMMU unit and hardware ID the function
 * resolves to (ArchIommuResolvePci). It must be connected. The answer is only
 * good until that domain is destroyed, so ask again for every message that is
 * handed out.
 *
 * Call it from thread context, after DMAIOMMUStartWait has returned OS_EOK
 * once. Takes the DMA manager registry lock and the manager lock, and calls
 * nothing outside the DMA code and ArchIommuResolvePci, which never blocks. A
 * caller may hold locks of the interrupt code. The DMA code only calls
 * InterruptPciMessageGetDoorbellPage there, which takes no lock.
 *
 * @param segment          PCI segment group of the function.
 * @param requesterId      PCI requester ID of the function: the bus number in
 *                         bits 15:8, the device number in bits 7:3 and the
 *                         function number in bits 2:0.
 * @param physicalPage     Physical address of the 4 KiB doorbell page, as
 *                         InterruptPciMessageGetDoorbellPage names it.
 * @param deviceAddressOut Receives the device address of the page on success.
 *                         Unchanged on failure.
 * @return OS_EOK when found. OS_ENOENT when the function has no such mapping:
 *         no DMA manager exists, no started IOMMU unit translates for the
 *         function, its domain does not exist or is not connected, or the
 *         domain does not map the page. OS_ECANCELLED if the DMA manager is
 *         closing. OS_EINVALPARAMS if deviceAddressOut is NULL.
 */
KERNELAPI oserr_t KERNELABI
DMADoorbellGetPciDeviceAddress(
    _In_  uint32_t  segment,
    _In_  uint16_t  requesterId,
    _In_  uint64_t  physicalPage,
    _Out_ uint64_t* deviceAddressOut);

#endif //!__DMA_DOORBELL_H__
