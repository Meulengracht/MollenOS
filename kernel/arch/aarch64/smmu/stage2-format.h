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
 * ARM SMMU Stage-2 Table Format
 * The Arm stage 2 table format for the shared page table builder
 * (memory/dma/iommu/page-table.h), used by both SMMUv3 and MMU-500. It turns
 * table links and 4 KiB page mappings into the descriptors of stage2.h.
 */

#ifndef __ARM_SMMU_STAGE2_FORMAT_H__
#define __ARM_SMMU_STAGE2_FORMAT_H__

#include "stage2.h"
#include "../../../memory/dma/iommu/page-table.h"

// Size of the table memory pool that each SMMUv3 and MMU-500 unit creates
// (2 MiB, 512 pages of 4 KiB). The pool holds the stage 2 tables of every
// address space of the unit and the unit's own tables and queues. The page
// table builder refuses a mapping whose worst-case number of table pages is
// larger than the pool.
#define ARM_SMMU_MEMORY_POOL_SIZE (2U * 1024U * 1024U)

/**
 * @brief Returns the stage 2 table format for a device address width.
 *
 * Widths above 39 bits need 4 levels, and the walk starts at Arm level 0.
 * Widths up to 39 bits use 3 levels, and the walk starts at Arm level 1. The
 * caller must cap the width at 48 bits, the most that 4 levels translate.
 *
 * @param addressBits Device address width of the unit in bits (32 to 48).
 * @return The 4-level or the 3-level format. Never NULL.
 */
KERNELABI KERNELAPI const DMAIOMMUPageTableFormat_t*
ArmSMMUStage2FormatGet(
    _In_ uint32_t addressBits);

/**
 * @brief Returns the Arm level number where the stage 2 walk of format starts.
 *
 * Arm numbers the levels of the 4 KiB granule 0 to 3, and level 3 holds the
 * leaf entries. A 4-level format starts at level 0, and a 3-level format at
 * level 1. The SMMUv3 S2VTCR and the MMU-500 CBn_TCR take this number in
 * their SL0 field, written as 2 minus the start level.
 *
 * @param format A format returned by ArmSMMUStage2FormatGet.
 * @return 0 for a 4-level format, 1 for a 3-level format.
 */
static inline uint32_t
ArmSMMUStage2RootLevel(
    _In_ const DMAIOMMUPageTableFormat_t* format)
{
    return ARM_SMMU_S2_LEVEL_COUNT - format->Levels;
}

#endif //!__ARM_SMMU_STAGE2_FORMAT_H__
