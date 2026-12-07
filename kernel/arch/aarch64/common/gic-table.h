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
 * ARM64 GIC interrupt IDs in the interrupt table
 * The GIC reports an interrupt ID when an interrupt arrives. The shared kernel
 * keeps its handlers in a table, and the table index of a GIC interrupt is its
 * GIC ID. This file decides which IDs may have a handler there.
 *
 * IDs that may have a handler:
 *   IDs 0..1019 (SGIs, PPIs and SPIs) below the count the GIC reports.
 *   Extended SPIs (IDs 4096 and up) below the extended count the GIC reports.
 *   LPIs (IDs 8192 and up) below the LPI count the GIC reports. The GICv3
 *   backend reports the block of INTERRUPT_LPI_SLOT_COUNT once LPIs are on.
 * All other IDs may not: the special GIC responses 1020..1023, the extended
 * PPIs 1056..1119 that the driver keeps disabled, the unused ranges between
 * the blocks, and LPIs past the reported count.
 */

#ifndef __VALI_ARM64_GIC_TABLE_H__
#define __VALI_ARM64_GIC_TABLE_H__

#include <os/osdefs.h>

/**
 * @brief The number of interrupt IDs a GIC supports, in each of its three ranges.
 * The GIC backend fills this in when it starts, and the checks below use it.
 *
 * InterruptCount: Number of IDs in the 0..1019 range. IDs from this count up
 *                 to 1019 may not have a handler. Never above
 *                 ARM64_GIC_SPECIAL_ID_BASE (1020).
 * ExtendedCount:  Number of extended SPIs, starting at ID
 *                 INTERRUPT_EXTENDED_SPI_BASE. Zero when the GIC has none.
 *                 Never above INTERRUPT_EXTENDED_SPI_MAX_COUNT.
 * LpiCount:       Number of LPIs, starting at ID INTERRUPT_LPI_BASE. Zero
 *                 when LPIs are off. Never above INTERRUPT_LPI_SLOT_COUNT,
 *                 and always zero on RPi builds, which have no LPI slots.
 */
struct Arm64GicInterruptCounts {
    unsigned int InterruptCount;
    unsigned int ExtendedCount;
    unsigned int LpiCount;
};

/**
 * @brief Set which GIC interrupt IDs may have a handler in the interrupt table.
 *
 * Call once on the boot CPU, after the GIC backend has read its interrupt
 * counts and before any interrupt is enabled. Arm64GicHasTableSlot reads these
 * values without a lock, so they must not change once interrupts can arrive.
 *
 * @param counts Interrupt counts reported by the GIC backend. Copied, so the
 *               caller may reuse it afterwards.
 * @return OS_EOK on success, or OS_EINVALPARAMS if a count is too large. The
 *         previous counts are kept on failure.
 */
KERNELAPI oserr_t KERNELABI
Arm64GicTableInitialize(
    _In_ const struct Arm64GicInterruptCounts* counts);

/**
 * @brief Check whether a GIC interrupt ID may have a handler. The table index
 * of such an ID is the ID itself.
 *
 * @param interruptId Interrupt ID as decoded from the GIC acknowledge register,
 *                    or as described by firmware.
 * @return true if this GIC has the ID and it may have a handler. false for
 *         the special IDs 1020..1023, IDs the GIC did not report and IDs
 *         between the ranges.
 */
KERNELAPI bool KERNELABI
Arm64GicHasTableSlot(
    _In_ unsigned int interruptId);

#endif //!__VALI_ARM64_GIC_TABLE_H__
