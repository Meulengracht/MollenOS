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
 *
 * X86 power-off and reset (ArchSystemPower).
 * Power-off: ACPI sleep state S5.
 * Reset: the ACPI reset register, then the reset control register at port
 *        0xCF9, then the keyboard controller's reset line.
 */
#define __MODULE "POWR"

#include <acpiinterface.h>
#include <arch/interrupts.h>
#include <arch/io.h>
#include <arch/utils.h>
#include <debug.h>
#include <os/types/deviceio.h>

// Reset control register of the PCI chipset. Bit 1 asks for a hard reset
// (power is cycled), bit 2 starts the reset.
#define __RESET_CONTROL_PORT     0xCF9
#define __RESET_CONTROL_HARD     0x02
#define __RESET_CONTROL_START    0x04

// The keyboard controller's command port. While status bit 1 is set, the
// controller has not taken the last command yet. Command 0xFE pulses the
// CPU reset line.
#define __KBC_COMMAND_PORT       0x64
#define __KBC_STATUS_INPUT_FULL  0x02
#define __KBC_PULSE_RESET        0xFE

// A port read takes about one microsecond. The waits below count port reads
// instead of using the system timer, as they run with interrupts disabled
// and the timer may need interrupts to advance.
#define __PORT_READS_PER_WAIT    100000

// Gives a reset that was just started time to happen, by reading the
// keyboard controller status __PORT_READS_PER_WAIT times.
static void
__WaitForReset(void)
{
    size_t status;

    for (size_t i = 0; i < __PORT_READS_PER_WAIT; i++) {
        if (ReadDirectIo(DeviceIoPortBased, __KBC_COMMAND_PORT, 1, &status) != OS_EOK) {
            ERROR("ArchSystemPower: reading port 0x%x failed while waiting for the reset", __KBC_COMMAND_PORT);
            return;
        }
    }
}

static oserr_t
__PowerOff(void)
{
#ifdef __OSCONFIG_ACPI_SUPPORT
    ACPI_STATUS status;

    if (AcpiAvailable() == ACPI_NOT_AVAILABLE) {
        ERROR("ArchSystemPower: no ACPI, so the machine cannot be turned off");
        return OS_ENOTSUPPORTED;
    }

    // The preparation runs the firmware's _PTS method, which may sleep, so it
    // runs with interrupts enabled.
    status = AcpiEnterSleepStatePrep(ACPI_STATE_S5);
    if (ACPI_FAILURE(status)) {
        ERROR("ArchSystemPower: preparing ACPI S5 failed: 0x%x", status);
        return OS_EUNKNOWN;
    }

    // Entering S5 only returns when it fails. Interrupts stay disabled, as
    // the caller halts this core next.
    InterruptDisable();
    status = AcpiEnterSleepState(ACPI_STATE_S5);
    ERROR("ArchSystemPower: entering ACPI S5 failed: 0x%x", status);
    return OS_EUNKNOWN;
#else
    ERROR("ArchSystemPower: ACPI is not built in, so the machine cannot be turned off");
    return OS_ENOTSUPPORTED;
#endif
}

// Selects a hard reset in the reset control register, then starts it.
static oserr_t
__ResetThroughControlRegister(void)
{
    oserr_t oserr;

    oserr = WriteDirectIo(DeviceIoPortBased, __RESET_CONTROL_PORT, 1, __RESET_CONTROL_HARD);
    if (oserr != OS_EOK) {
        WARNING("ArchSystemPower: selecting a hard reset at port 0x%x failed: %u", __RESET_CONTROL_PORT, oserr);
        return oserr;
    }
    oserr = WriteDirectIo(DeviceIoPortBased, __RESET_CONTROL_PORT, 1, __RESET_CONTROL_HARD | __RESET_CONTROL_START);
    if (oserr != OS_EOK) {
        WARNING("ArchSystemPower: starting the reset at port 0x%x failed: %u", __RESET_CONTROL_PORT, oserr);
        return oserr;
    }
    return OS_EOK;
}

static oserr_t
__Reboot(void)
{
    oserr_t oserr;
    size_t  status;

#ifdef __OSCONFIG_ACPI_SUPPORT
    if (AcpiAvailable() != ACPI_NOT_AVAILABLE) {
        // AcpiReset fails when the FADT describes no reset register.
        ACPI_STATUS acpiStatus = AcpiReset();
        if (ACPI_FAILURE(acpiStatus)) {
            WARNING("ArchSystemPower: the ACPI reset failed: 0x%x", acpiStatus);
        } else {
            __WaitForReset();
            WARNING("ArchSystemPower: the ACPI reset did not reset the machine");
        }
    }
#endif

    InterruptDisable();
    oserr = __ResetThroughControlRegister();
    if (oserr == OS_EOK) {
        __WaitForReset();
        WARNING("ArchSystemPower: the reset control register did not reset the machine");
    }

    // Wait for the keyboard controller to take commands, then pulse reset.
    status = __KBC_STATUS_INPUT_FULL;
    for (size_t i = 0; i < __PORT_READS_PER_WAIT && (status & __KBC_STATUS_INPUT_FULL); i++) {
        oserr = ReadDirectIo(DeviceIoPortBased, __KBC_COMMAND_PORT, 1, &status);
        if (oserr != OS_EOK) {
            ERROR("ArchSystemPower: reading the keyboard controller status failed: %u", oserr);
            return OS_EUNKNOWN;
        }
    }
    oserr = WriteDirectIo(DeviceIoPortBased, __KBC_COMMAND_PORT, 1, __KBC_PULSE_RESET);
    if (oserr != OS_EOK) {
        ERROR("ArchSystemPower: writing the keyboard controller reset failed: %u", oserr);
        return OS_EUNKNOWN;
    }
    __WaitForReset();
    ERROR("ArchSystemPower: the keyboard controller did not reset the machine");
    return OS_EUNKNOWN;
}

oserr_t
ArchSystemPower(
    _In_ enum OSSystemPowerKind kind)
{
    switch (kind) {
        case OSSYSTEMPOWER_OFF:
            return __PowerOff();
        case OSSYSTEMPOWER_REBOOT:
            return __Reboot();
        default:
            return OS_EINVALPARAMS;
    }
}
