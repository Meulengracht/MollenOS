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
 * ARM SMMU Stage-2 Page-Table Descriptors
 * Bit definitions for the 4 KiB stage-2 translation table format shared by
 * SMMUv3 and MMU-500.
 *
 * On ARM, stage-2 tables translate a device's DMA address directly into a
 * physical RAM address. A 48-bit address is walked across up to four 4 KiB
 * levels (levels 0 through 3), where each 4 KiB table holds 512 64-bit entries
 * indexed by 9 bits of the address. A walk that starts at level 1 may join up
 * to 16 root pages into one table, so that it covers 40 to 43 bits. Individual
 * controllers may cap the address width below 48 bits during hardware
 * probing. The shared page table builder
 * (memory/dma/iommu/page-table.c) handles that geometry and the walk, and
 * stage2-format.c turns these bits into its table format. Register layouts and
 * TLB invalidations live in each backend driver.
 */

#ifndef __ARM_SMMU_STAGE2_H__
#define __ARM_SMMU_STAGE2_H__

// The 4 KiB granule has levels 0 to 3, and level 3 holds the page entries. A
// walk with fewer than 4 levels starts at a higher level number.
#define ARM_SMMU_S2_LEVEL_COUNT       4U

// Input address bits that a walk translates with a root of one page: 48 from
// level 0 and 39 from level 1.
#define ARM_SMMU_S2_LEVEL0_INPUT_BITS 48U
#define ARM_SMMU_S2_LEVEL1_INPUT_BITS 39U

// The output (physical) address sizes where a stage 2 walk with the 4 KiB
// granule must not start at level 0. The walk starts at level 1 and joins
// root pages instead (see stage2-format.h).
#define ARM_SMMU_S2_NO_LEVEL0_OUTPUT_BITS_40 40U
#define ARM_SMMU_S2_NO_LEVEL0_OUTPUT_BITS_42 42U

// A stage 2 walk may join at most 16 root tables (pages) into one, so the
// root page shift of the shared builder is at most 4.
#define ARM_SMMU_S2_MAX_ROOT_PAGE_SHIFT 4U

// Highest device address a 4-level walk translates, and the bits [47:12] of
// a descriptor that hold the physical address of a table or a page.
#define ARM_SMMU_S2_ADDRESS_LIMIT     0x0000FFFFFFFFFFFFULL
#define ARM_SMMU_S2_ADDRESS_MASK      0x0000FFFFFFFFF000ULL

// Bits [1:0] tell hardware whether a 64-bit entry is empty (0), points to a
// next-level table (3 at levels 0..2), or maps a final 4 KiB page (3 at level 3).
// Tables and pages share the value 3 and are told apart by table depth.
// Larger block mappings (2 MiB or 1 GiB entries) are left out here so every
// mapping uses uniform 4 KiB pages.
#define ARM_SMMU_S2_TYPE_MASK         3ULL
#define ARM_SMMU_S2_INVALID           0ULL
#define ARM_SMMU_S2_TABLE             3ULL
#define ARM_SMMU_S2_PAGE              3ULL

// Stage-2 access permissions (bits [7:6]) enable device reads and writes
// independently, so a write-only buffer sets WRITE alone. Stage-2 also uses a
// separate Access Flag (bit 10) that must be set on valid pages to prevent a
// hardware fault on first access when software manages access tracking.
#define ARM_SMMU_S2_PERMISSION_MASK   (3ULL << 6)
#define ARM_SMMU_S2_READ              (1ULL << 6)
#define ARM_SMMU_S2_WRITE             (1ULL << 7)
#define ARM_SMMU_S2_ACCESS_FLAG       (1ULL << 10)

// Shareability (bits [9:8]) and memory type (bits [5:2]) describe how DMA
// transfers interact with CPU caches. Outer-shareable write-back assumes the
// controller's forced write-back feature (S2FWB) is turned off. These bits
// describe the target DMA buffer, separately from how the CPU maps table RAM.
#define ARM_SMMU_S2_SHAREABILITY_MASK (3ULL << 8)
#define ARM_SMMU_S2_OUTER_SHAREABLE   (2ULL << 8)
#define ARM_SMMU_S2_INNER_SHAREABLE   (3ULL << 8)
#define ARM_SMMU_S2_MEMORY_MASK       (15ULL << 2)
#define ARM_SMMU_S2_NORMAL_UNCACHED   (5ULL << 2)
#define ARM_SMMU_S2_NORMAL_WRITE_BACK (15ULL << 2)

// Device memory for a page of device registers, such as an interrupt
// controller's doorbell. In the memory type field (bits [5:2]), an upper half
// of 0 selects device memory and the lower half selects how strict it is. A
// lower half of 1 is Device-nGnRE: writes are not
// gathered into one, not reordered, and the bus may acknowledge a write before
// it reaches the device. Linux maps MMIO pages of a domain the same way
// (ARM_LPAE_PTE_MEMATTR_DEV in io-pgtable-arm.c). The bus treats device memory
// as outer shareable whatever the shareability bits hold.
#define ARM_SMMU_S2_DEVICE_NGNRE      (1ULL << 2)

// Bit 54 blocks instruction fetches from device-mapped pages. On hardware with
// extended execute-never support, bits [54:53] act as a two-bit field where
// binary 10 denies execution at all privilege levels (setting bit 53 as well
// would allow privileged execution). Hardware dirty tracking (DBM) and
// contiguous-page hints stay disabled on these entries.
#define ARM_SMMU_S2_EXECUTE_NEVER     (1ULL << 54)

#endif //!__ARM_SMMU_STAGE2_H__
