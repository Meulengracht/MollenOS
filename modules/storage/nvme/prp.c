/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * The PRP builder. See prp.h for the rules and the interface. It checks
 * every segment before it writes anything, so a refused piece leaves the
 * list as it was.
 */

#include "prp.h"

#define __PAGE_OFFSET(address) ((address) & (NVME_PRP_PAGE_SIZE - 1U))

// Checks the shape of the segments and counts the pages they cover.
static oserr_t
__CheckSegments(
    _In_  const struct DMASegment* segments,
    _In_  uint32_t                 segmentCount,
    _Out_ uint64_t*                pageCountOut,
    _Out_ const char**             reasonOut)
{
    uint64_t pageCount = 0;
    uint32_t i;

    if (segmentCount == 0) {
        *reasonOut = "the piece has no segments";
        return OS_EINVALPARAMS;
    }

    if (segments[0].Address & 0x3U) {
        *reasonOut = "the first segment does not start on a four byte boundary";
        return OS_ENOTSUPPORTED;
    }

    for (i = 0; i < segmentCount; i++) {
        uint64_t start = segments[i].Address;
        uint64_t length = segments[i].Length;

        if (length == 0) {
            *reasonOut = "a segment is empty";
            return OS_EINVALPARAMS;
        }
        if (start > UINT64_MAX - length) {
            *reasonOut = "a segment wraps around the end of the address space";
            return OS_EINVALPARAMS;
        }
        if (i > 0 && __PAGE_OFFSET(start) != 0) {
            *reasonOut = "a segment after the first does not start on a page boundary";
            return OS_ENOTSUPPORTED;
        }
        if (i + 1 < segmentCount && __PAGE_OFFSET(start + length) != 0) {
            *reasonOut = "a segment before the last does not end on a page boundary";
            return OS_ENOTSUPPORTED;
        }

        // The pages the segment touches, from the page of its first byte to
        // the page of its last byte.
        pageCount += ((start + length - 1U) / NVME_PRP_PAGE_SIZE) - (start / NVME_PRP_PAGE_SIZE) + 1U;
    }

    *pageCountOut = pageCount;
    return OS_EOK;
}

oserr_t
NvmePrpBuild(
    _In_  const struct DMASegment* segments,
    _In_  uint32_t                 segmentCount,
    _In_  const NvmePrpList_t*     list,
    _Out_ uint64_t*                prp1Out,
    _Out_ uint64_t*                prp2Out,
    _Out_ const char**             reasonOut)
{
    uint64_t pageCount;
    uint32_t entry = 0;
    uint32_t i;
    oserr_t  oserr;

    *reasonOut = NULL;

    oserr = __CheckSegments(segments, segmentCount, &pageCount, reasonOut);
    if (oserr != OS_EOK) {
        return oserr;
    }

    *prp1Out = segments[0].Address;
    *prp2Out = 0;
    if (pageCount == 1) {
        return OS_EOK;
    }

    // Two pages: PRP2 is the start of the second page. It is the next page
    // of the first segment, or the start of the second segment.
    if (pageCount == 2) {
        if (segmentCount == 1) {
            *prp2Out = segments[0].Address - __PAGE_OFFSET(segments[0].Address) + NVME_PRP_PAGE_SIZE;
        } else {
            *prp2Out = segments[1].Address;
        }
        return OS_EOK;
    }

    // More pages: the list holds every page after the first.
    if (pageCount - 1U > list->Capacity) {
        *reasonOut = "the piece needs more PRP list entries than the list holds";
        return OS_ENOTSUPPORTED;
    }

    if (list->Address & 0x7U) {
        *reasonOut = "the PRP list does not start on an eight byte boundary";
        return OS_ENOTSUPPORTED;
    }

    if (__PAGE_OFFSET(list->Address) + (pageCount - 1U) * sizeof(uint64_t) > NVME_PRP_PAGE_SIZE) {
        *reasonOut = "the PRP list would cross a page boundary";
        return OS_ENOTSUPPORTED;
    }

    for (i = 0; i < segmentCount; i++) {
        uint64_t page = segments[i].Address - __PAGE_OFFSET(segments[i].Address);
        uint64_t end = segments[i].Address + segments[i].Length;

        // The first page of the first segment is PRP1.
        if (i == 0) {
            page += NVME_PRP_PAGE_SIZE;
        }
        for (; page < end; page += NVME_PRP_PAGE_SIZE) {
            list->Entries[entry++] = page;
        }
    }
    
    *prp2Out = list->Address;
    return OS_EOK;
}
