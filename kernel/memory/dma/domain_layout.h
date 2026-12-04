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
 * Address settings of a translated DMA domain that a system call creates.
 * The kernel picks them, not the device manager (docs/iommu-patch-4b.md, B5).
 */

#ifndef __DMA_DOMAIN_LAYOUT_H__
#define __DMA_DOMAIN_LAYOUT_H__

#include <os/osdefs.h>
#include <os/types/pci_window.h>

#include "iova.h"

// Device addresses are handed out in 4 KiB granules.
#define DMA_DOMAIN_GRANULE 0x1000ULL

// The lowest device address a domain hands out. Address 0 and the first
// megabyte stay unused, so a device that uses a zero or small stray address
// always faults.
#define DMA_DOMAIN_FIRST_ADDRESS 0x100000ULL

// Most ranges a domain keeps out of use after overlapping ranges are merged.
// A PCI root normally has two to four memory windows.
#define DMA_DOMAIN_MAX_RESERVED 16U

// Set in every requester group of a domain created by a system call. Device
// manager IDs are 32 bits, so such a group never equals the host ID that a
// direct attachment uses as its requester group.
#define DMA_DOMAIN_REQUESTER_GROUP_BIT (1ULL << 63)

/**
 * @brief The address settings for one translated domain.
 *
 * AddressLimit is the highest device address (inclusive) that any member may
 * use. Bounds is the part of the address space that addresses are handed out
 * from: it starts at DMA_DOMAIN_FIRST_ADDRESS and ends at AddressLimit,
 * rounded down to a granule. The first ReservedCount entries of Reserved are
 * ranges inside Bounds that are never handed out. They are sorted, granule
 * aligned and do not overlap. RequesterGroup is the domain ID with
 * DMA_DOMAIN_REQUESTER_GROUP_BIT set.
 */
typedef struct DMADomainLayout {
    uint64_t       AddressLimit;
    uint64_t       RequesterGroup;
    DMAIOVARange_t Bounds;
    uint32_t       ReservedCount;
    DMAIOVARange_t Reserved[DMA_DOMAIN_MAX_RESERVED];
} DMADomainLayout_t;

/**
 * @brief Works out the address settings of a translated domain.
 *
 * Does not allocate or touch hardware.
 *
 * Every memory window of the PCI roots behind the domain is kept out of use.
 * A device address inside such a window can be taken by another device on the
 * bus and never reach the IOMMU. Each window is widened to whole granules and
 * cut to Bounds. Windows outside Bounds are left out, and windows that overlap
 * are merged. Port I/O windows are ignored. The same window may be passed more
 * than once, for example when two requesters sit below one root.
 *
 * @param id           Domain ID from DMAManagerAllocateDomainID. It must be
 *                     nonzero and must not have DMA_DOMAIN_REQUESTER_GROUP_BIT set.
 * @param addressLimit Lowest of the limits that apply: the one the device
 *                     manager asked for and the one of every route.
 * @param windows      Memory windows of the PCI roots, in bus addresses.
 * @param windowCount  Number of entries in windows. It can be 0.
 * @param layoutOut    Receives the settings on success. Unchanged on failure.
 * @return OS_EOK on success. OS_EINVALPARAMS for a NULL output, a NULL window
 *         list with a nonzero count, an invalid ID or an invalid window.
 *         OS_ENOTSUPPORTED if addressLimit leaves no granule above
 *         DMA_DOMAIN_FIRST_ADDRESS, or if more than DMA_DOMAIN_MAX_RESERVED
 *         ranges remain after merging.
 */
KERNELABI oserr_t KERNELAPI
DMADomainLayoutBuild(
    _In_  uint64_t                       id,
    _In_  uint64_t                       addressLimit,
    _In_  const struct PciAddressWindow* windows,
    _In_  uint32_t                       windowCount,
    _Out_ DMADomainLayout_t*             layoutOut);

#endif //!__DMA_DOMAIN_LAYOUT_H__
