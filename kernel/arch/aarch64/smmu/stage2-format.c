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
 * Encodes and decodes stage 2 descriptors for the shared page table builder.
 * The 3-level and the 4-level format differ only in their level count,
 * because Arm uses the same table and page descriptors at every level.
 */

#include "stage2-format.h"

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

// 48-bit device addresses: the walk starts at Arm level 0.
static const DMAIOMMUPageTableFormat_t g_format4Levels = {
    .Levels      = 4U,
    .EncodeTable = __EncodeTable,
    .EncodeLeaf  = __EncodeLeaf,
    .IsTable     = __IsTable,
    .GetAddress  = __GetAddress
};

// Up to 39-bit device addresses: the walk starts at Arm level 1.
static const DMAIOMMUPageTableFormat_t g_format3Levels = {
    .Levels      = 3U,
    .EncodeTable = __EncodeTable,
    .EncodeLeaf  = __EncodeLeaf,
    .IsTable     = __IsTable,
    .GetAddress  = __GetAddress
};

const DMAIOMMUPageTableFormat_t*
ArmSMMUStage2FormatGet(
    _In_ uint32_t addressBits)
{
    return addressBits > 39U ? &g_format4Levels : &g_format3Levels;
}
