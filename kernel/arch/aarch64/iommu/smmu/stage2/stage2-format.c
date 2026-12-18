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
 * Encodes and decodes stage 2 descriptors for the shared page table builder,
 * and picks the walk the architecture allows for a unit's address sizes. The
 * formats differ only in their level count and in the size of their root,
 * because Arm uses the same table and page descriptors at every level.
 */

#include <arm64/stage2-format.h>

// The joined root of 16 pages must be one the shared builder accepts.
_Static_assert(ARM_SMMU_S2_MAX_ROOT_PAGE_SHIFT <= DMA_IOMMU_PAGE_TABLE_MAX_ROOT_PAGE_SHIFT,
               "the shared page table builder must accept every Arm stage 2 root size");

// Table descriptor that links the next 4 KiB table. Arm uses the same table
// descriptor at every level above the leaf, so level is not needed.
static uint64_t
__EncodeTable(
    _In_ uint64_t     tableAddress,
    _In_ unsigned int level)
{
    (void)level;
    return tableAddress | ARM_SMMU_S2_TABLE;
}

// Page descriptor for one 4 KiB page. Every page gets the access flag (so the
// first access does not fault), execute never and outer shareability. A RAM
// page is write-back memory, and a device register page is Device-nGnRE
// memory. Read and write permission follow direction, as described at
// EncodeLeaf in page-table.h.
static uint64_t
__EncodeLeaf(
    _In_ uint64_t              pageAddress,
    _In_ enum DMADirection     direction,
    _In_ enum DMAIOMMUPageKind kind)
{
    uint64_t attributes;

    attributes = ARM_SMMU_S2_PAGE | ARM_SMMU_S2_ACCESS_FLAG | ARM_SMMU_S2_EXECUTE_NEVER |
                 ARM_SMMU_S2_OUTER_SHAREABLE;
    if (kind == DMAIOMMUPageDeviceRegister) {
        attributes |= ARM_SMMU_S2_DEVICE_NGNRE;
    } else {
        attributes |= ARM_SMMU_S2_NORMAL_WRITE_BACK;
    }
    if (direction != DMAFromDevice) {
        attributes |= ARM_SMMU_S2_READ;
    }
    if (direction != DMAToDevice) {
        attributes |= ARM_SMMU_S2_WRITE;
    }
    return pageAddress | attributes;
}

// An entry above the leaf table links a table when its type bits [1:0] hold
// the table value. The type bits mean the same at every such level.
static bool
__IsTable(
    _In_ uint64_t     entry,
    _In_ unsigned int level)
{
    (void)level;
    return (entry & ARM_SMMU_S2_TYPE_MASK) == ARM_SMMU_S2_TABLE;
}

// Physical address of the next table, held in bits [47:12].
static uint64_t
__GetAddress(
    _In_ uint64_t entry)
{
    return entry & ARM_SMMU_S2_ADDRESS_MASK;
}

// Up to 48-bit device addresses: the walk starts at Arm level 0 with a root
// of one page.
static const DMAIOMMUPageTableFormat_t g_format4Levels = {
    .Levels        = 4U,
    .EncodeTable   = __EncodeTable,
    .EncodeLeaf    = __EncodeLeaf,
    .IsTable       = __IsTable,
    .GetAddress    = __GetAddress,
    .RootPageShift = 0U
};

// The walk starts at Arm level 1. Entry n has a root of 2^n joined pages and
// translates 39 + n address bits: 39 bits with one page, 40 bits with 2 pages,
// 41 with 4, 42 with 8 and 43 with 16.
static const DMAIOMMUPageTableFormat_t g_format3Levels[ARM_SMMU_S2_MAX_ROOT_PAGE_SHIFT + 1U] = {
    { .Levels = 3U, .EncodeTable = __EncodeTable, .EncodeLeaf = __EncodeLeaf,
      .IsTable = __IsTable, .GetAddress = __GetAddress, .RootPageShift = 0U },
    { .Levels = 3U, .EncodeTable = __EncodeTable, .EncodeLeaf = __EncodeLeaf,
      .IsTable = __IsTable, .GetAddress = __GetAddress, .RootPageShift = 1U },
    { .Levels = 3U, .EncodeTable = __EncodeTable, .EncodeLeaf = __EncodeLeaf,
      .IsTable = __IsTable, .GetAddress = __GetAddress, .RootPageShift = 2U },
    { .Levels = 3U, .EncodeTable = __EncodeTable, .EncodeLeaf = __EncodeLeaf,
      .IsTable = __IsTable, .GetAddress = __GetAddress, .RootPageShift = 3U },
    { .Levels = 3U, .EncodeTable = __EncodeTable, .EncodeLeaf = __EncodeLeaf,
      .IsTable = __IsTable, .GetAddress = __GetAddress, .RootPageShift = 4U }
};

// Returns false for the output address sizes where the Arm architecture does
// not allow a stage 2 walk with the 4 KiB granule to start at level 0: 40 and
// 42 bits (see stage2-format.h).
static bool
__Level0StartAllowed(
    _In_ uint32_t outputBits)
{
    return outputBits != ARM_SMMU_S2_NO_LEVEL0_OUTPUT_BITS_40 && outputBits != ARM_SMMU_S2_NO_LEVEL0_OUTPUT_BITS_42;
}

uint32_t
ArmSMMUStage2InputBitsLimit(
    _In_ uint32_t outputBits)
{
    // A level 0 start reaches 48 bits. Without it, device addresses stay as
    // wide as the output addresses: 40 bits with 2 joined root pages, or
    // 42 bits with 8.
    if (__Level0StartAllowed(outputBits)) {
        return ARM_SMMU_S2_LEVEL0_INPUT_BITS;
    }
    return outputBits;
}

const DMAIOMMUPageTableFormat_t*
ArmSMMUStage2FormatGet(
    _In_ uint32_t inputBits,
    _In_ uint32_t outputBits)
{
    // The rule, in three steps (see stage2-format.h for the reason):
    // 1. Up to 39 input bits fit a level 1 start with a root of one page.
    // 2. Above that, a level 0 start is used unless the output address size
    //    is 40 or 42 bits.
    // 3. Otherwise the walk stays at level 1, and the root doubles in size
    //    for each input bit above 39: 2 pages for 40 bits, 8 pages for 42.
    if (inputBits > ArmSMMUStage2InputBitsLimit(outputBits)) {
        return NULL;
    }

    if (inputBits <= ARM_SMMU_S2_LEVEL1_INPUT_BITS) {
        return &g_format3Levels[0];
    }

    if (__Level0StartAllowed(outputBits)) {
        return &g_format4Levels;
    }
    return &g_format3Levels[inputBits - ARM_SMMU_S2_LEVEL1_INPUT_BITS];
}
