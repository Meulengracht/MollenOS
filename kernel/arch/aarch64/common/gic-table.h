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
 * ARM64 GIC interrupt ID to interrupt table index mapping
 * The GIC reports an interrupt ID when an interrupt arrives. The shared kernel
 * keeps its handlers in a table, and each table slot has an index. These are
 * two different numbers. This file is the one place that turns one into the
 * other.
 *
 * Table layout:
 *   IDs 0..1019 (SGIs, PPIs and SPIs) use the same number as table index.
 *   IDs 1020..1023 are special GIC responses and have no table slot.
 *   Extended SPIs (IDs 4096 and up) use a block of table slots that starts
 *   at INTERRUPT_EXTENDED_TABLE_BASE, in the same order as their IDs.
 *   All other IDs, such as LPIs (8192 and up), have no table slot.
 */

#ifndef __VALI_ARM64_GIC_TABLE_H__
#define __VALI_ARM64_GIC_TABLE_H__

#include <os/osdefs.h>

/**
 * @brief The number of interrupt IDs a GIC supports, in each of its two ranges.
 * The GIC backend fills this in when it starts, and the table layout below is
 * built from it.
 *
 * InterruptCount: Number of IDs in the 0..1019 range. IDs from this count up
 *                 to 1019 get no table slot. Never above
 *                 ARM64_GIC_SPECIAL_ID_BASE (1020).
 * ExtendedCount:  Number of extended SPIs, starting at ID
 *                 INTERRUPT_EXTENDED_SPI_BASE. Zero when the GIC has none.
 *                 Never above INTERRUPT_EXTENDED_SPI_MAX_COUNT.
 */
struct Arm64GicInterruptCounts {
    unsigned int InterruptCount;
    unsigned int ExtendedCount;
};

/**
 * @brief Set how many GIC interrupt IDs have a slot in the interrupt table.
 *
 * Call once on the boot CPU, after the GIC backend has read its interrupt
 * counts and before any interrupt is enabled. The lookups below read these
 * values without a lock, so they must not change once interrupts can arrive.
 *
 * @param counts Interrupt counts reported by the GIC backend. Copied, so the
 *               caller may reuse it afterwards.
 * @return OS_EOK on success, or OS_EINVALPARAMS if a count is too large. The
 *         previous layout is kept on failure.
 */
KERNELAPI oserr_t KERNELABI
Arm64GicTableInitialize(
    _In_ const struct Arm64GicInterruptCounts* counts);

/**
 * @brief Find the interrupt table index used for a GIC interrupt ID.
 *
 * @param interruptId Interrupt ID as decoded from the GIC acknowledge register,
 *                    or as described by firmware.
 * @param tableIndex  Receives the table index on success. Not changed on failure.
 * @return OS_EOK on success, or OS_ENOENT if the ID has no table slot. That
 *         covers special IDs 1020..1023, IDs the GIC did not report, IDs
 *         between the two ranges, LPIs, and the one extended SPI whose slot
 *         is kept free for interrupt group handles (see INTERRUPT_GROUP_TAG).
 */
KERNELAPI oserr_t KERNELABI
Arm64GicIdToTableIndex(
    _In_  unsigned int interruptId,
    _Out_ uint32_t*    tableIndex);

/**
 * @brief Find the GIC interrupt ID that a table index belongs to.
 *
 * This is the reverse of Arm64GicIdToTableIndex. Table indexes that are not
 * used by a GIC ID, such as the Pi 4 MSI block, report failure.
 *
 * @param tableIndex  Interrupt table index.
 * @param interruptId Receives the GIC interrupt ID on success. Not changed on failure.
 * @return OS_EOK on success, or OS_ENOENT if no GIC ID uses this table index.
 */
KERNELAPI oserr_t KERNELABI
Arm64GicTableIndexToId(
    _In_  uint32_t      tableIndex,
    _Out_ unsigned int* interruptId);

#endif //!__VALI_ARM64_GIC_TABLE_H__
