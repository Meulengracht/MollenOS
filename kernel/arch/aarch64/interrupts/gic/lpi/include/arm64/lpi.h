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
 * GICv3 LPI tables and the set of free LPIs
 * An LPI (Locality-specific Peripheral Interrupt) has no wire. Its settings
 * live in two tables in RAM that the kernel hands to the GIC:
 *   Property table: one byte per LPI, shared by all CPUs. Bit 0 enables the
 *                   LPI, and bits 7:2 hold its priority.
 *   Pending table:  one bit per interrupt ID, written by the GIC. Each CPU's
 *                   redistributor has its own. Only the boot CPU has one.
 * This file holds both tables, the set of LPI IDs that are free to hand out,
 * and the enable bit of each LPI. gicv3.c gives the tables to the boot CPU's
 * redistributor and turns LPIs on.
 *
 * Only generic AArch64 builds have LPIs. RPi builds do not compile this file.
 */

#ifndef __VALI_ARM64_GICV3_LPI_H__
#define __VALI_ARM64_GICV3_LPI_H__

#include <os/osdefs.h>

// The number of interrupt ID bits the tables are sized for. 14 bits is the
// smallest number a GIC with LPIs supports. IDs then go up to 16383, so the
// tables cover the LPIs 8192 to 16383. Only the first
// INTERRUPT_LPI_SLOT_COUNT of them are ever handed out.
#define ARM64_GIC_LPI_ID_BITS 14U

/**
 * @brief Where the LPI tables are, as the redistributor needs to be told.
 *
 * PropertyTable: Physical address of the property table, 4 KiB aligned.
 * PendingTable:  Physical address of the boot CPU's pending table, 64 KiB
 *                aligned and zeroed.
 * Cached:        True when the CPU reaches both tables through its cache.
 *                The redistributor must then be told to read them the same
 *                way, or be told they are non-cacheable (see gicv3.c).
 */
struct Arm64GicLpiTables {
    uint64_t PropertyTable;
    uint64_t PendingTable;
    bool     Cached;
};

/**
 * @brief Allocate and fill the property table and the boot CPU's pending
 * table from the device memory pool.
 *
 * Every property byte gets the priority that SPIs get, with the LPI
 * disabled. The pending table is all zero. When the pool is cached, both
 * tables are written back to RAM before this returns, so the GIC can read
 * them without the CPU cache.
 *
 * Call once on the boot CPU, before LPIs are on and before any secondary CPU
 * starts.
 *
 * @param tablesOut Receives where the tables are. Only valid on success.
 * @return OS_EOK on success. OS_EBUSY if the tables already exist. An error
 *         from the device pool if an allocation failed. The failure is
 *         logged, and nothing stays allocated.
 */
KERNELAPI oserr_t KERNELABI
Arm64GicLpiCreateTables(
    _Out_ struct Arm64GicLpiTables* tablesOut);

/**
 * @brief Free the tables again, after the redistributor could not be set up.
 *
 * Only valid while the tables are not in use, that is before
 * Arm64GicLpiMarkTablesInUse. The redistributor must have EnableLPIs clear.
 *
 * @return OS_EOK on success. OS_EBUSY if the tables are in use, and they are
 *         kept. An error from the device pool if a table could not be given
 *         back. That failure is logged, and the table is never used again.
 */
KERNELAPI oserr_t KERNELABI
Arm64GicLpiDestroyTables(void);

/**
 * @brief Record that the boot CPU's redistributor now reads the tables.
 *
 * From here on the tables are kept until shutdown, and the functions below
 * hand out and change LPIs. Call once, after Arm64GicLpiCreateTables
 * succeeded and EnableLPIs was set.
 *
 * @return OS_EOK on success. OS_EINVALPARAMS if the tables are missing or
 *         already in use. That failure is logged, and nothing changes.
 */
KERNELAPI oserr_t KERNELABI
Arm64GicLpiMarkTablesInUse(void);

/**
 * @brief Tell whether LPIs are on: the boot CPU's redistributor reads the
 * tables and LPIs can be handed out.
 *
 * The answer only changes on the boot CPU while the GIC is set up, so it can
 * be read without a lock after that.
 *
 * @return True after Arm64GicLpiMarkTablesInUse succeeded, false otherwise.
 */
KERNELAPI bool KERNELABI
Arm64GicLpiTablesInUse(void);

/**
 * @brief Take the lowest free LPI.
 *
 * Taking the lowest ID keeps the LPIs in use close together, so they share
 * as few parts of the interrupt table as possible. The property byte is not
 * changed. Can be called with interrupts disabled.
 *
 * @param lpiOut Receives the LPI's interrupt ID, from INTERRUPT_LPI_BASE.
 * @return OS_EOK on success, OS_ENOTSUPPORTED if LPIs are off, or OS_EOOM if
 *         all INTERRUPT_LPI_SLOT_COUNT LPIs are taken.
 */
KERNELAPI oserr_t KERNELABI
Arm64GicLpiAllocate(
    _Out_ unsigned int* lpiOut);

/**
 * @brief Put an LPI back in the free set.
 *
 * The property byte is not changed. The caller must have disabled the LPI
 * and made sure nothing can raise it any more. Can be called with interrupts
 * disabled.
 *
 * @param lpi Interrupt ID that Arm64GicLpiAllocate handed out.
 * @return OS_EOK on success, OS_ENOTSUPPORTED if LPIs are off, or
 *         OS_EINVALPARAMS if lpi is outside the LPI block or is not taken.
 */
KERNELAPI oserr_t KERNELABI
Arm64GicLpiFree(
    _In_ unsigned int lpi);

/**
 * @brief Set or clear the enable bit in an LPI's property byte.
 *
 * Only the byte in RAM changes. The GIC may keep reading an older copy of it
 * until it is told to read the byte again (the ITS INV command). The caller
 * must issue a barrier (DSB) before that command, so the new byte has reached
 * RAM when the GIC reads it. Can be called with interrupts disabled.
 *
 * @param lpi    Interrupt ID that Arm64GicLpiAllocate handed out.
 * @param enable True to enable the LPI, false to disable it.
 * @return OS_EOK on success, OS_ENOTSUPPORTED if LPIs are off, or
 *         OS_EINVALPARAMS if lpi is outside the LPI block or is not taken.
 */
KERNELAPI oserr_t KERNELABI
Arm64GicLpiSetEnabled(
    _In_ unsigned int lpi,
    _In_ bool         enable);

#endif //!__VALI_ARM64_GICV3_LPI_H__
