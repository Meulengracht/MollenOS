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
 * Address settings of a translated DMA domain that a system call creates
 * (docs/iommu-patch-4b.md, B5).
 */

#include <debug.h>
#include <string.h>

#include "domain_layout.h"

// Works out the last address of Bounds: addressLimit rounded down so the
// range ends on a granule. Returns false if no granule fits above
// DMA_DOMAIN_FIRST_ADDRESS.
static bool
__BoundsLast(
    _In_  uint64_t  addressLimit,
    _Out_ uint64_t* lastOut)
{
    const uint64_t mask = DMA_DOMAIN_GRANULE - 1;
    uint64_t       last;

    // A limit whose low bits are all set already ends on a granule. This also
    // covers UINT64_MAX, where adding one to the limit would wrap to zero.
    if ((addressLimit & mask) == mask) {
        last = addressLimit;
    } else if ((addressLimit & ~mask) == 0) {
        return false;
    } else {
        last = (addressLimit & ~mask) - 1;
    }

    if (last < DMA_DOMAIN_FIRST_ADDRESS + mask) {
        return false;
    }

    *lastOut = last;
    return true;
}

// Adds one range to the sorted list. Every range it overlaps is merged into
// it first. Entries in the list never overlap each other, so taking in one
// entry cannot make the range reach an entry it did not already overlap.
// Ranges that only touch stay separate, which the allocator accepts. Returns
// OS_ENOTSUPPORTED if the list is full.
static oserr_t
__AddReserved(
    _InOut_ DMADomainLayout_t* layout,
    _In_    DMAIOVARange_t     range)
{
    uint32_t index = 0;

    while (index < layout->ReservedCount) {
        DMAIOVARange_t* entry = &layout->Reserved[index];

        if (range.First > entry->Last || entry->First > range.Last) {
            index++;
            continue;
        }

        // Take the entry into the range and remove it. The next entry moves
        // into this index, so index stays where it is.
        range.First = entry->First < range.First ? entry->First : range.First;
        range.Last = entry->Last > range.Last ? entry->Last : range.Last;
        memmove(
            entry,
            entry + 1,
            (layout->ReservedCount - index - 1) * sizeof(DMAIOVARange_t)
        );
        layout->ReservedCount--;
    }

    if (layout->ReservedCount == DMA_DOMAIN_MAX_RESERVED) {
        return OS_ENOTSUPPORTED;
    }

    for (index = 0; index < layout->ReservedCount; index++) {
        if (layout->Reserved[index].First > range.First) {
            break;
        }
    }

    memmove(
        &layout->Reserved[index + 1],
        &layout->Reserved[index],
        (layout->ReservedCount - index) * sizeof(DMAIOVARange_t)
    );
    layout->Reserved[index] = range;
    layout->ReservedCount++;
    return OS_EOK;
}

oserr_t
DMADomainLayoutBuild(
    _In_  uint64_t                       id,
    _In_  uint64_t                       addressLimit,
    _In_  const struct PciAddressWindow* windows,
    _In_  uint32_t                       windowCount,
    _Out_ DMADomainLayout_t*             layoutOut)
{
    const uint64_t    mask = DMA_DOMAIN_GRANULE - 1;
    DMADomainLayout_t layout;
    oserr_t           status;

    if (layoutOut == NULL || (windows == NULL && windowCount != 0) ||
        id == 0 || (id & DMA_DOMAIN_REQUESTER_GROUP_BIT) != 0) {
        ERROR("DMADomainLayoutBuild: invalid domain ID %llu, windows %p or output %p",
              (unsigned long long)id, (const void*)windows, (void*)layoutOut);
        return OS_EINVALPARAMS;
    }

    memset(&layout, 0, sizeof(layout));
    layout.AddressLimit = addressLimit;
    layout.RequesterGroup = id | DMA_DOMAIN_REQUESTER_GROUP_BIT;
    layout.Bounds.First = DMA_DOMAIN_FIRST_ADDRESS;
    if (!__BoundsLast(addressLimit, &layout.Bounds.Last)) {
        ERROR("DMADomainLayoutBuild: address limit 0x%llx of domain %llu leaves no room above 0x%llx",
              (unsigned long long)addressLimit, (unsigned long long)id,
              (unsigned long long)DMA_DOMAIN_FIRST_ADDRESS);
        return OS_ENOTSUPPORTED;
    }

    for (uint32_t i = 0; i < windowCount; i++) {
        const struct PciAddressWindow* window = &windows[i];
        DMAIOVARange_t                 range;

        if (!__PciWindowValid(window)) {
            ERROR("DMADomainLayoutBuild: window %u of domain %llu is invalid",
                  i, (unsigned long long)id);
            return OS_EINVALPARAMS;
        }

        if (window->Space == PciAddressIo) {
            continue;
        }

        // Widen the window to whole granules. Rounding the last address up
        // cannot wrap, since it only sets the low bits.
        range.First = window->BusBase & ~mask;
        range.Last = (window->BusBase + window->Length - 1) | mask;
        if (range.Last < layout.Bounds.First || range.First > layout.Bounds.Last) {
            continue;
        }

        // Bounds start and end on granules, so the cut range does too.
        if (range.First < layout.Bounds.First) {
            range.First = layout.Bounds.First;
        }
        if (range.Last > layout.Bounds.Last) {
            range.Last = layout.Bounds.Last;
        }

        status = __AddReserved(&layout, range);
        if (status != OS_EOK) {
            ERROR("DMADomainLayoutBuild: domain %llu needs more than %u reserved ranges",
                  (unsigned long long)id, DMA_DOMAIN_MAX_RESERVED);
            return status;
        }
    }

    *layoutOut = layout;
    return OS_EOK;
}
