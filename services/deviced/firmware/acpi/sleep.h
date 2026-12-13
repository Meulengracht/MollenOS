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
 * deviced's part of turning the machine off through ACPI sleep state S5
 * (docs/acpi-device-bus-design.md, D9 and D10). sleep.c implements it. Only
 * built when deviced runs the AML interpreter.
 *
 * The kernel writes the PM1 control registers in the last step of power-off,
 * with the other CPUs halted. The values it writes (SLP_TYPa and SLP_TYPb)
 * come from the \_S5 object, which is AML, so deviced reads them once and
 * hands them over with FirmwareSleepValuesSet. The firmware's _PTS method
 * must run before that last step. deviced runs it when it has stopped every
 * driver of a power-off.
 *
 * Both functions call ACPICA, so they run on the AML thread (namespace.c).
 */

#ifndef __FIRMWARE_ACPI_SLEEP_H__
#define __FIRMWARE_ACPI_SLEEP_H__

#include <os/osdefs.h>

/**
 * @brief Reads SLP_TYPa and SLP_TYPb of \_S5 and gives them to the kernel
 * (FirmwareSleepValuesSet). Runs once, after the namespace has loaded.
 *
 * A hardware-reduced FADT without a sleep control and sleep status register
 * can't enter S5 through ACPI (generic AArch64 turns off with PSCI), so
 * nothing is read there. A missing or malformed \_S5 is logged, and
 * power-off then answers OS_ENOTSUPPORTED in the kernel. Every outcome is
 * logged with one line.
 */
__EXTERN void
AcpiSleepValuesHandOver(void);

/**
 * @brief Prepares S5 after every driver has stopped for a power-off.
 *
 * Runs AcpiEnterSleepStatePrep(ACPI_STATE_S5), which evaluates _PTS(5) and
 * _SST. Then disables every GPE and clears the status bits of the fixed
 * events, so that no SCI arrives while the kernel writes the sleep registers.
 * Does nothing when the \_S5 values were not handed to the kernel, as the
 * kernel then refuses the power-off.
 *
 * @return OS_EOK when S5 is prepared, or when there was nothing to prepare.
 *         OS_EUNKNOWN when ACPICA failed. The failure is logged.
 */
__EXTERN oserr_t
AcpiSleepPowerOffPrepare(void);

#endif //!__FIRMWARE_ACPI_SLEEP_H__
