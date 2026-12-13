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
 * The values and registers the kernel needs for the last step of power-off
 * and reboot through ACPI (docs/acpi-device-bus-design.md, D9).
 *
 * - The SLP_TYPa and SLP_TYPb values of S5 come from the \_S5 object, which
 *   is AML. deviced stores them here once through the
 *   FirmwareSleepValuesSet system call (kernel/api/firmware.c).
 * - AcpiRegisterWrite writes one FADT register (a generic address
 *   structure) in memory or I/O port space, in place of ACPICA's AcpiHwWrite.
 * - AcpiSleepStateEnter clears the PM1 status registers and writes the PM1
 *   control registers (or the sleep registers of a hardware-reduced FADT)
 *   to enter S5, in place of ACPICA's AcpiEnterSleepState.
 * - AcpiResetRegisterWrite writes the FADT reset value to the reset register,
 *   as ACPICA's AcpiReset does.
 */

#ifndef __VALI_ACPI_SLEEP_H__
#define __VALI_ACPI_SLEEP_H__

#include <os/osdefs.h>
#include <acpi.h>

/**
 * @brief Stores the SLP_TYPa and SLP_TYPb values of one sleep state. The
 * values are stored once. A later call changes nothing.
 *
 * @param sleepState Must be ACPI_STATE_S5, the only state the kernel enters.
 * @param sleepTypeA The SLP_TYP value for the PM1a control register.
 * @param sleepTypeB The SLP_TYP value for the PM1b control register.
 * @return OS_EOK, OS_EEXISTS when values were stored before (they are kept),
 *         or OS_EINVALPARAMS for another sleep state or a value that does not
 *         fit the 3-bit SLP_TYP field.
 */
KERNELAPI oserr_t KERNELABI
AcpiSleepValuesSet(
    _In_ uint32_t sleepState,
    _In_ uint8_t  sleepTypeA,
    _In_ uint8_t  sleepTypeB);

/**
 * @brief Gives the stored SLP_TYPa and SLP_TYPb values of one sleep state.
 *
 * x86 power-off asks this function before it turns the machine off.
 *
 * @param sleepState     Must be ACPI_STATE_S5.
 * @param sleepTypeAOut  Receives the SLP_TYP value for PM1a control.
 * @param sleepTypeBOut  Receives the SLP_TYP value for PM1b control.
 * @return OS_EOK, OS_ENOENT when no values were stored (no \_S5, or the
 *         interpreter did not run), or OS_EINVALPARAMS for another state or a
 *         NULL pointer.
 */
KERNELAPI oserr_t KERNELABI
AcpiSleepValuesGet(
    _In_  uint32_t sleepState,
    _Out_ uint8_t* sleepTypeAOut,
    _Out_ uint8_t* sleepTypeBOut);

/**
 * @brief Writes a value to one FADT register, with one access.
 *
 * Follows ACPICA's AcpiHwWrite for the registers of the FADT. The register
 * must be in SystemMemory or SystemIO space. ACPICA refuses PCI configuration
 * space here too. The access width is the register's bit width when that is
 * 8, 16, 32 or 64 and the bit offset is 0, else the access size field, else
 * the bit width rounded up. I/O port accesses are at most 32 bits wide. A
 * register that needs more than one access is refused.
 *
 * A memory register is mapped with the flags that ArchFirmwareClassifyMemory
 * picks, and the mapping is kept. The writes happen while the other CPUs are
 * halted, and removing a mapping would wait for them.
 *
 * @param reg   The register, for example XPm1aControlBlock of the FADT copy.
 * @param value The value to write. Bits above the access width are dropped.
 * @return OS_EOK. OS_ENOENT for a register with address 0, which means the
 *         firmware has none. OS_ENOTSUPPORTED for another address space, an
 *         access size above 64 bits or a register that needs more than one
 *         access. OS_EINVALPARAMS for a memory address that isn't aligned to
 *         the access width. Or the error of the mapping or the port write.
 */
KERNELAPI oserr_t KERNELABI
AcpiRegisterWrite(
    _In_ const ACPI_GENERIC_ADDRESS* reg,
    _In_ uint64_t                    value);

/**
 * @brief Writes the FADT reset value to the FADT reset register.
 *
 * Follows ACPICA's AcpiReset: the FADT must set ACPI_FADT_RESET_REGISTER and
 * name a register. A register in I/O port space gets one 8-bit write. A
 * register in memory is written with AcpiRegisterWrite. The function returns
 * when the write is done. Whether the machine resets is up to the hardware.
 *
 * @return OS_EOK when the value was written. OS_ENOENT when there is no FADT
 *         or the FADT names no reset register. Otherwise the error of the
 *         write, which is also logged.
 */
KERNELAPI oserr_t KERNELABI
AcpiResetRegisterWrite(void);

/**
 * @brief Writes the stored SLP_TYP values to enter a sleep state.
 *
 * Follows ACPICA's AcpiHwLegacySleep: WAK_STS is cleared in the PM1a and
 * PM1b status registers, then every fixed event status bit. PM1a and PM1b
 * control are read and or-ed together, SLP_TYP and SLP_EN are cleared, then
 * SLP_TYPa and SLP_TYPb are written to PM1a and PM1b, and then the same
 * values with SLP_EN set. ACPICA also clears the GPE status bits and enables
 * the wake GPEs. The kernel does neither: it has no GPE state, deviced
 * disabled every GPE when it prepared the power-off, and waking from S5 is
 * not supported. A write that fails stops the sequence, so SLP_EN is never
 * written after a failed status write.
 * A hardware-reduced FADT gets AcpiHwExtendedSleep instead: the wake status
 * bit is written to the sleep status register, then SLP_TYPa and SLP_EN to
 * the sleep control register. The caller runs _PTS before (deviced does that
 * in its shutdown), halts the other CPUs and disables interrupts. The CPU
 * caches are not written back: ACPICA only does that for S1 to S3, where
 * memory keeps its contents.
 *
 * @param sleepState Must be ACPI_STATE_S5.
 * @return OS_EOK when the writes were done. Whether the machine turns off is
 *         up to the hardware, so a caller that gets OS_EOK back must wait.
 *         OS_ENOENT when no values were stored, OS_EINVALPARAMS for another
 *         state. Otherwise the error of the FADT copy or of a register
 *         access, which is also logged.
 */
KERNELAPI oserr_t KERNELABI
AcpiSleepStateEnter(
    _In_ uint32_t sleepState);

#endif //!__VALI_ACPI_SLEEP_H__
