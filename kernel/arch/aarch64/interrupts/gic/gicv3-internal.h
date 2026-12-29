/**
 * Copyright 2026, Philip Meulengracht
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
 * Internal declarations shared between gicv3.c and gicv3-redistributor.c.
 */

#ifndef __VALI_ARM64_GICV3_INTERNAL_H__
#define __VALI_ARM64_GICV3_INTERNAL_H__

#include <component/cpu.h>
#include <debug.h>
#include <machine.h>
#include <arch/types.h>
#include <arm64/layout.h>
#include <arm64/cpu.h>
#include <arm64/gic.h>
#include <arm64/gic-ids.h>
#include <arm64/memory.h>
#include <arm64/platform.h>
#include <arm64/poll.h>
#if INTERRUPT_LPI_SLOT_COUNT > 0
#include <arm64/lpi.h>
#endif
#include "registers-v2.h"
#include "registers-v3.h"

#define GIC_FRAME_SIZE       0x10000U
#define GIC_RD_SIZE          (2U * GIC_FRAME_SIZE)
#define GIC_PIDR2            0xffe8U

// GIC_PIDR2.ArchRev[7:4] is the architecture revision of a GIC register frame:
// 3 for GICv3, and 4 for GICv4 and GICv4.1. A GICv4 is driven through its
// GICv3 interface only. Virtual LPIs are never used, the VLPI frames are never
// mapped, and GICR_VPROPBASER and GICR_VPENDBASER are never written.
#define GIC_PIDR2_ARCH_MASK  0xf0U
#define GIC_PIDR2_ARCH_SHIFT 4U
#define GIC_PIDR2_ARCH_GICV3 0x30U
#define GIC_PIDR2_ARCH_GICV4 0x40U
#define GICD_IROUTER         0x6000U
#define GICD_RWP             (1U << 31)
#define GICD_RSS             (1U << 26)
#define GICD_DS              (1U << 6)
#define GICD_ARE             (1U << 4)
#define GICR_TYPER           0x8U
#define GICR_WAKER           0x14U
#define GICR_ENABLE_LPIS     (1U << 0)
#define GICR_RWP             (1U << 3)
#define GICR_SLEEP           (1U << 1)
#define GICR_CHILDREN_ASLEEP (1U << 2)
#define GICR_LAST            (1ULL << 4)
#define GICR_VLPIS           (1ULL << 1)
#define ICC_CTLR_RSS         (1ULL << 18)
#define ICC_CTLR_EOIMODE     (1ULL << 1)
#define GIC_ICACTIVER        0x380U

// GICR_TYPER.PPInum [31:27] says whether a redistributor has extended PPIs:
// 0 for none, 1 for IDs 1056-1087 and 2 for IDs 1056-1119. Other values are
// reserved. Extended PPIs continue the private register arrays of the SGI
// frame: bit 32 onwards of each one-bit array (the second and third 32-bit
// register) and byte 32 onwards of the priority array.
#define GICR_PPINUM_SHIFT     27U
#define GICR_PPINUM_MASK      0x1fU
#define GICR_PPINUM_MAX       2U
#define GIC_EXTENDED_PPI_BASE 1056U

// GICD_TYPER.ESPI (bit 8) says the extended SPI range exists. ESPI_range
// [31:27] then gives its size as 32 * (ESPI_range + 1) IDs, from ID 4096.
#define GICD_ESPI             (1U << 8)
#define GICD_ESPI_RANGE_SHIFT 27U
#define GICD_ESPI_RANGE_MASK  0x1fU

// Extended SPIs have their own copy of each distributor register array. The
// first register of each array covers ID 4096, and they use the same bit and
// byte layout as the classic arrays.
#define GICD_IGROUPR_E       0x1000U
#define GICD_ISENABLER_E     0x1200U
#define GICD_ICENABLER_E     0x1400U
#define GICD_ICPENDR_E       0x1800U
#define GICD_ICACTIVER_E     0x1c00U
#define GICD_IPRIORITYR_E    0x2000U
#define GICD_ICFGR_E         0x3000U
#define GICD_IROUTER_E       0x8000U

// __Initialize maps one 64 KiB distributor frame. The highest extended
// register, IROUTER<n>E for ID 5119, ends at 0x8000 + 1024 * 8 = 0xa000.
_Static_assert(GICD_IROUTER_E + (GICD_ESPI_RANGE_MASK + 1) * 32 * 8 <= GIC_FRAME_SIZE,
    "Extended SPI registers must fit in the mapped distributor frame");

// GICD_TYPER.LPIS (bit 17) says the GIC supports LPIs. IDbits [23:19] is the
// number of interrupt ID bits the GIC supports, minus one.
#define GICD_LPIS         (1U << 17)
#define GICD_IDBITS_SHIFT 19U
#define GICD_IDBITS_MASK  0x1fU

// GICR_TYPER.PLPIS (bit 0) says a redistributor supports physical LPIs.
#define GICR_PLPIS (1ULL << 0)

// GICR_CTLR.EnableLPIs (GICR_ENABLE_LPIS above) turns LPIs on for one
// redistributor. While it is set, the GIC may hold on to what the two base
// registers below say, so they are only written while it is clear.
// GICR_PROPBASER and GICR_PENDBASER give a redistributor its LPI property
// table and pending table (see <arm64/lpi.h>), and say how the GIC reaches
// them:
//   IDbits [4:0], GICR_PROPBASER only: the number of interrupt ID bits the
//     property table covers, minus one.
//   InnerCache [9:7]: how the GIC caches the table. 1 is non-cacheable, and
//     7 is write-back with read and write allocation.
//   Shareability [11:10]: 0 is non-shareable and 1 inner shareable. Inner
//     shareable means the GIC sees what the CPU has in its cache. A GIC that
//     cannot do that answers 0 when it is read back.
//   Physical_Address: bits [51:12] of GICR_PROPBASER, [51:16] of
//     GICR_PENDBASER. The tables are 4 KiB and 64 KiB aligned.
//   OuterCache [58:56]: 0 means the same as InnerCache. The kernel always
//     writes 0.
//   PTZ [62], GICR_PENDBASER only: the pending table is all zero, so the GIC
//     does not have to read it. The bit always reads back as 0.
#define GICR_PROPBASER                0x70U
#define GICR_PENDBASER                0x78U
#define GICR_PROPBASER_IDBITS_MASK    0x1fULL
#define GICR_PROPBASER_ADDRESS_MASK   0x000ffffffffff000ULL
#define GICR_PENDBASER_ADDRESS_MASK   0x000fffffffff0000ULL
#define GICR_PENDBASER_PTZ            (1ULL << 62)
#define GICR_BASER_INNER_CACHE_SHIFT  7U
#define GICR_BASER_INNER_CACHE_MASK   (7ULL << GICR_BASER_INNER_CACHE_SHIFT)
#define GICR_BASER_NON_CACHEABLE      (1ULL << GICR_BASER_INNER_CACHE_SHIFT)
#define GICR_BASER_WRITE_BACK         (7ULL << GICR_BASER_INNER_CACHE_SHIFT)
#define GICR_BASER_SHAREABILITY_SHIFT 10U
#define GICR_BASER_SHAREABILITY_MASK  (3ULL << GICR_BASER_SHAREABILITY_SHIFT)
#define GICR_BASER_INNER_SHAREABLE    (1ULL << GICR_BASER_SHAREABILITY_SHIFT)

/**
 * @brief The register arrays of one set of interrupt lines.
 * Each field is the offset of the first register of an array. That first
 * register covers the ID in IdBase. Each 32-bit register then covers 32
 * (one bit each), 16 (two bits each) or 4 (one byte each) IDs, and IROUTER
 * has one 64-bit register per ID. SPIs use the distributor frame. Extended
 * PPIs use the SGI frame of their CPU's redistributor, and have no
 * Configuration or Router array that the kernel uses (both are 0).
 */
struct __GicRegisterArrays {
    unsigned int IdBase;
    unsigned int Group;
    unsigned int SetEnable;
    unsigned int ClearEnable;
    unsigned int ClearPending;
    unsigned int ClearActive;
    unsigned int Priority;
    unsigned int Configuration;
    unsigned int Router;
};

/**
 * @brief The lines a GIC supports in one ID range.
 * IDs First up to (not including) End exist in hardware and use Registers.
 * End equals First when the range is empty.
 */
struct __GicLineRange {
    const struct __GicRegisterArrays* Registers;
    unsigned int                      First;
    unsigned int                      End;
};

extern int      g_gicV3NeedsRangeSelector;
extern uint32_t g_gicV3Architecture;

/**
 * @brief Polls a 32-bit GIC register until all bits in mask read as zero.
 *
 * @param base   Mapped register frame base address.
 * @param offset Byte offset of the register within base.
 * @param mask   Bitmask that must clear before returning.
 * @return OS_EOK when cleared, or an error on timeout or timer failure.
 */
oserr_t
GicV3WaitClear(
    _In_ uintptr_t    base,
    _In_ unsigned int offset,
    _In_ uint32_t     mask);

/**
 * @brief Reads the architecture revision of a mapped distributor or
 * redistributor frame.
 *
 * @param frame Mapped GIC register frame base address.
 * @return GIC_PIDR2_ARCH_GICV3, GIC_PIDR2_ARCH_GICV4, or 0 if unsupported.
 */
uint32_t
GicV3ReadArchitecture(
    _In_ uintptr_t frame);

/**
 * @brief Computes the byte offset of the register holding line within an array.
 *
 * @param registers      Register array descriptor covering line.
 * @param base           Offset of the first register in the array.
 * @param line           Interrupt ID within the range.
 * @param idsPerRegister Number of IDs packed in each 32-bit register.
 * @return Byte offset from the frame base.
 */
unsigned int
GicV3ArrayRegister(
    _In_ const struct __GicRegisterArrays* registers,
    _In_ unsigned int                      base,
    _In_ unsigned int                      line,
    _In_ unsigned int                      idsPerRegister);

/**
 * @brief Disables every interrupt line in a range. Caller waits for RWP.
 *
 * @param frame Mapped distributor or redistributor SGI frame base address.
 * @param range Line range to disable.
 */
void
GicV3DisableLineRange(
    _In_ uintptr_t                    frame,
    _In_ const struct __GicLineRange* range);

/**
 * @brief Assigns Group 1, clears pending/active state, and sets default
 * priority for every line in a disabled range.
 *
 * @param frame Mapped distributor or redistributor SGI frame base address.
 * @param range Disabled line range to reset.
 */
void
GicV3ResetLineState(
    _In_ uintptr_t                    frame,
    _In_ const struct __GicLineRange* range);

/**
 * @brief Discovers and maps a redistributor frame for every CPU core.
 *
 * @return OS_EOK when all cores matched a valid redistributor, or an error.
 */
oserr_t
GicV3DiscoverRedistributors(void);

/**
 * @brief Initializes the calling CPU's redistributor and ICC system-register
 * interface.
 *
 * @return OS_EOK on success, or an error code if setup fails.
 */
oserr_t
GicV3InitializeCore(void);

/**
 * @brief Enables physical LPIs on the boot CPU's redistributor when supported.
 *
 * @param core            Boot CPU platform block with its mapped redistributor.
 * @param distributorType Cached GICD_TYPER register value.
 * @return Number of usable LPI table slots, or 0 if LPIs remain disabled.
 */
unsigned int
GicV3StartLpis(
    _In_ ArchCpuCoreBlock_t* core,
    _In_ uint32_t                distributorType);

#endif //!__VALI_ARM64_GICV3_INTERNAL_H__
