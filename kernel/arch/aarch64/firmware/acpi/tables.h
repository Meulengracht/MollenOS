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
 */

#ifndef __VALI_AARCH64_ACPI_TABLES_H__
#define __VALI_AARCH64_ACPI_TABLES_H__

#include <acpi.h>
#include <arm64/acpi.h>
#include <arm64/cpu.h>
#include <arm64/gic-ids.h>
#include <arm64/platform.h>
#include <firmware/acpi/tables.h>

// GICv2 addresses target CPUs with an 8-bit bitmask, limiting it to 8 CPUs.
// Reject any MADT listing more CPUs, because the driver cannot route interrupts
// to extra cores.
#define ARM64_ACPI_GICV2_CPUS 8U

// Cap how many ITS (Interrupt Translation Service) controllers we accept.
// Each entry is checked against all earlier ones for duplicate IDs and
// overlapping register ranges, so an unbounded count could stall boot.
#define ARM64_ACPI_MAX_ITS 256U

/**
 * @brief Reads enabled CPUs and GIC hardware details from the MADT.
 *
 * Supports one GICv2 or GICv3 distributor (the main interrupt controller block).
 * Global platform state stays untouched if anything fails.
 *
 * For GICv3, Interrupt Translation Service (ITS) IDs and register ranges are
 * copied out before releasing the table. No ITS hardware registers are accessed.
 *
 * @param description Receives CPU records and GIC addresses. BootIndex is set
 *                    to the entry matching the boot CPU's hardware ID (MPIDR).
 * @return OS_EOK on success, or an error if the MADT is missing, malformed, or
 *         uses unsupported features.
 */
__EXTERN oserr_t
Arm64AcpiReadMadt(
    _InOut_ struct Arm64AcpiPlatformDescription* description);

/**
 * @brief Reads the non-secure EL1 physical timer interrupt from the GTDT.
 *
 * This is the per-CPU hardware timer that the kernel accesses through CPU
 * system registers.
 *
 * @param platform Receives the timer's Private Peripheral Interrupt (PPI) number
 *                 and kernel interrupt flags.
 * @return OS_EOK on success, or an error if the GTDT is missing or uses an
 *         unsupported timer configuration.
 */
__EXTERN oserr_t
Arm64AcpiReadGtdt(
    _InOut_ struct Arm64Platform* platform);

/**
 * @brief Reads which firmware call method (SMC or HVC) PSCI uses from the FADT.
 *
 * PSCI (Power State Coordination Interface) is the firmware interface used to
 * power on secondary CPUs. The FADT must be revision 5.1 or newer, mark the
 * system as hardware-reduced ACPI (no legacy x86 power hardware), and advertise
 * PSCI support.
 *
 * @param platform Receives whether CPU power-on calls use SMC (secure monitor)
 *                 or HVC (hypervisor).
 * @return OS_EOK on success, or an error if the FADT is missing or fails these
 *         requirements.
 */
__EXTERN oserr_t
Arm64AcpiReadFadt(
    _InOut_ struct Arm64Platform* platform);

#endif //!__VALI_AARCH64_ACPI_TABLES_H__
