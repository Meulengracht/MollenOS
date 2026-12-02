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
 * The PRP builder of the NVMe driver. It turns the DMA segments of one
 * mapped piece into the PRP1 and PRP2 fields of a command, with a PRP list
 * when the piece covers more than two memory pages. It depends on nothing
 * but these types, so the host tests compile prp.c as it is.
 *
 * The rules (NVMe base specification, "Physical Region Page Entry and
 * List", with 4 KiB memory pages):
 * - PRP1 may point anywhere in a page, at a four byte boundary.
 * - Every following entry must point to the start of a page. So every
 *   segment after the first must start on a page boundary, and every
 *   segment before the last must end on one.
 * - With two pages, PRP2 points to the second page. With more, PRP2 points
 *   to a list that holds the address of every page after the first.
 */

#ifndef __NVME_PRP_H__
#define __NVME_PRP_H__

#include <os/osdefs.h>
#include <os/types/dma.h>

// The memory page size of the driver (CC.MPS = 0).
#define NVME_PRP_PAGE_SIZE 4096U

/**
 * @brief Where the PRP list of one command goes. Entries is the CPU address
 * of the list and Address its device address. Capacity is the number of
 * 8-byte entries it holds. The list must lie inside one memory page.
 */
typedef struct NvmePrpList {
    uint64_t* Entries;
    uint64_t  Address;
    uint32_t  Capacity;
} NvmePrpList_t;

/**
 * @brief Build PRP1 and PRP2 for the segments of one mapped piece. The list
 * is only written when the piece covers more than two pages.
 *
 * @param segments     The device segments of the piece, in buffer order.
 * @param segmentCount The number of segments, at least 1.
 * @param list         Where the PRP list goes, when one is needed.
 * @param prp1Out      Receives PRP1.
 * @param prp2Out      Receives PRP2: 0, the second page, or the list.
 * @param reasonOut    Receives the reason when the shape is refused, as text
 *                     for the log. Set to NULL on success.
 * @return OS_EOK, OS_EINVALPARAMS for no segments or an empty segment, or
 *         OS_ENOTSUPPORTED for a shape PRP entries cannot describe: a first
 *         address that is not four byte aligned, a segment that starts or
 *         ends off a page boundary where it must not, a list longer than
 *         its capacity, a list address that is not eight byte aligned, or a
 *         list that crosses a page boundary.
 */
extern oserr_t
NvmePrpBuild(
    _In_  const struct DMASegment* segments,
    _In_  uint32_t                 segmentCount,
    _In_  const NvmePrpList_t*     list,
    _Out_ uint64_t*                prp1Out,
    _Out_ uint64_t*                prp2Out,
    _Out_ const char**             reasonOut);

#endif //!__NVME_PRP_H__
