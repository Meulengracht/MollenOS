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

#include <dma/iommu/page-table.h>
#include <arm64/stage2.h>

// Size of the table memory pool that each SMMUv3 and MMU-500 unit creates
// (2 MiB, 512 pages of 4 KiB). The pool holds the stage 2 tables of every
// address space of the unit and the unit's own tables and queues. The page
// table builder reserves the worst-case number of table pages when a mapping
// is prepared, and refuses a mapping that needs more than the pool holds. Once
// the mapping is installed, the pages it did not need are back in the pool.
#define ARM_SMMU_MEMORY_POOL_SIZE (2U * 1024U * 1024U)

/**
 * @brief Returns the widest device address a unit with outputBits can translate.
 *
 * 40 or 42 bits when the output address size is 40 or 42 bits, and 48 bits
 * for every other output size. With 40 or 42 output bits there is no level 0
 * start, so device addresses are kept as wide as the output addresses. That
 * is the case the architecture describes (input size equal to output size),
 * and the one Linux handles. A unit with 40-bit output addresses then
 * translates 40-bit device addresses with a root of 2 joined pages. See
 * ArmSMMUStage2FormatGet for the rule.
 *
 * @param outputBits Output (physical) address size of the unit in bits.
 * @return outputBits for 40 and 42 bits, otherwise 48.
 */
KERNELABI uint32_t KERNELAPI
ArmSMMUStage2InputBitsLimit(
    _In_ uint32_t outputBits);

/**
 * @brief Returns the stage 2 table format the architecture allows for a unit.
 *
 * The rule, with the 4 KiB granule:
 * - Up to 39 input bits: 3 levels from Arm level 1, a root of one page.
 * - 40 or 42 input bits and an output address size of 40 or 42 bits:
 *   3 levels from Arm level 1, with a root of 2^(inputBits - 39) pages placed
 *   one after the other (2 pages for 40 bits, 8 pages for 42 bits).
 * - 40 to 48 input bits and any other output address size: 4 levels from Arm
 *   level 0, a root of one page.
 *
 * The reason for the joined root: the Arm architecture does not allow a
 * stage 2 walk with the 4 KiB granule to start at level 0 when the physical
 * address size is 40 or 42 bits (Arm DDI 0487 K.a, rule R_SRKBC). Hardware
 * that gets such a walk refuses it. An SMMUv3 marks the stream table entry
 * as illegal and logs C_BAD_STE (event 4) on the first transaction. A level 1
 * table of one page covers only 39 bits, so the walk must join root pages to
 * cover the rest. Linux does the same (arm_lpae_concat_mandatory in
 * io-pgtable-arm.c). With 44 bits and more a level 0 start is allowed. Units
 * with 32 or 36 output bits and wider device addresses (only MMU-500 reports
 * separate sizes) keep the level 0 start, as Linux does.
 *
 * The backends need nothing else from the format to describe the root: T0SZ
 * is 64 minus inputBits, SL0 comes from ArmSMMUStage2RootLevel, and the base
 * register takes the physical address of the root. The hardware works out the
 * root size from T0SZ and the start level. The shared builder aligns the root
 * to its size, as the base register requires.
 *
 * @param inputBits  Device (input) address width in bits, 32 to the value of
 *                   ArmSMMUStage2InputBitsLimit for outputBits.
 * @param outputBits Output (physical) address size of the unit in bits. For
 *                   SMMUv3 this is the same as inputBits.
 * @return The format, or NULL when inputBits is above the limit.
 */
KERNELABI KERNELAPI const DMAIOMMUPageTableFormat_t*
ArmSMMUStage2FormatGet(
    _In_ uint32_t inputBits,
    _In_ uint32_t outputBits);

/**
 * @brief Returns the Arm level number where the stage 2 walk of format starts.
 *
 * Arm numbers the levels of the 4 KiB granule 0 to 3, and level 3 holds the
 * leaf entries. A 4-level format starts at level 0, and a 3-level format at
 * level 1, whatever the size of its root. The SMMUv3 S2VTCR and the MMU-500
 * CBn_TCR take this number in their SL0 field, written as 2 minus the start
 * level.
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
