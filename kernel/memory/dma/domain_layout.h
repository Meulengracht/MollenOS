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
 * The kernel picks them, not the device manager.
 */

#ifndef __DMA_DOMAIN_LAYOUT_H__
#define __DMA_DOMAIN_LAYOUT_H__

#include <dma/iommu/backend.h>
#include <os/osdefs.h>
#include <os/types/pci_window.h>

#include "space/iova.h"

// Device addresses are handed out in 4 KiB granules.
#define DMA_DOMAIN_GRANULE 0x1000ULL

// The lowest device address a domain hands out. Address 0 and the first
// megabyte stay unused, so a device that uses a zero or small stray address
// always faults.
#define DMA_DOMAIN_FIRST_ADDRESS 0x100000ULL

// Most ranges a domain keeps out of use after overlapping ranges are merged.
// A PCI root normally has two to four memory windows, and an IOMMU unit adds at
// most DMA_IOMMU_MAX_RESERVED_RANGES ranges of its own. Few devices have memory
// that firmware keeps in use.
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
 * from: it starts at addressBase + DMA_DOMAIN_FIRST_ADDRESS and ends at
 * AddressLimit, rounded down to a granule. The first ReservedCount entries of
 * Reserved are ranges inside Bounds that are never handed out. They are sorted,
 * granule aligned and do not overlap. RequesterGroup is the domain ID with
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
 * The reserved ranges of the IOMMU unit are kept out of use as well, because
 * the unit never translates an access there. They are cut to Bounds and merged
 * in the same way as the windows.
 *
 * The firmware ranges are memory that firmware keeps in use through a device of
 * the domain. The domain maps each of them one to one, which means that the
 * device address equals the physical address. No buffer may get such an
 * address, so they are cut to Bounds, merged and kept out of use too. A range
 * that lies fully below DMA_DOMAIN_FIRST_ADDRESS needs no entry, as nothing is
 * handed out there.
 *
 * @param id             Domain ID from DMAManagerAllocateDomainID. It must be
 *                       nonzero and must not have DMA_DOMAIN_REQUESTER_GROUP_BIT set.
 * @param addressBase    Lowest device address in the translated window, aligned
 *                       to DMA_DOMAIN_GRANULE. Use 0 when the window starts at
 *                       device address 0. Bounds starts at
 *                       addressBase + DMA_DOMAIN_FIRST_ADDRESS so the first
 *                       megabyte of the window stays unmapped.
 * @param addressLimit   Lowest of the limits that apply: the one the device
 *                       manager asked for and the one of every route.
 * @param windows        Memory windows of the PCI roots, in bus addresses.
 * @param windowCount    Number of entries in windows. It can be 0.
 * @param unitRanges     Reserved ranges of the IOMMU unit, as
 *                       DMAIOMMUUnitGetReservedRanges returns them. They must
 *                       start and end on granules, which is not checked here.
 * @param unitRangeCount Number of entries in unitRanges. It can be 0.
 * @param firmwareRanges Physical ranges that firmware keeps in use through the
 *                       devices of the domain, as ArchIommuGetReservedMemory
 *                       returns them. They must start and end on granules,
 *                       which is not checked here.
 * @param firmwareRangeCount Number of entries in firmwareRanges. It can be 0.
 * @param layoutOut      Receives the settings on success. Unchanged on failure.
 * @return OS_EOK on success. OS_EINVALPARAMS for a NULL output, a NULL list
 *         with a nonzero count, an invalid ID, an unaligned or overflowing
 *         addressBase, or an invalid window. OS_ENOTSUPPORTED if addressLimit
 *         leaves no granule above addressBase + DMA_DOMAIN_FIRST_ADDRESS, or
 *         if more than DMA_DOMAIN_MAX_RESERVED ranges remain after merging.
 */
KERNELAPI oserr_t KERNELABI
DMADomainLayoutBuild(
    _In_  uint64_t                       id,
    _In_  uint64_t                       addressBase,
    _In_  uint64_t                       addressLimit,
    _In_  const struct PciAddressWindow* windows,
    _In_  uint32_t                       windowCount,
    _In_  const DMAIOMMUReservedRange_t* unitRanges,
    _In_  uint32_t                       unitRangeCount,
    _In_  const DMAIOMMUReservedRange_t* firmwareRanges,
    _In_  uint32_t                       firmwareRangeCount,
    _Out_ DMADomainLayout_t*             layoutOut);

#endif //!__DMA_DOMAIN_LAYOUT_H__
