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
 * X86 power-off and reset (ArchPlatformPower).
 * Power-off: ACPI sleep state S5. deviced has run _PTS already (its part of
 *            the shutdown). The kernel writes the PM1 status and control
 *            registers itself (firmware/acpi/sleep.h).
 * Reset: the ACPI reset register, then the reset control register at port
 *        0xCF9, then the keyboard controller's reset line.
 */
#define __MODULE "POWR"

#include <firmware/acpi/acpi.h>
#include <firmware/acpi/sleep.h>
#include <arch/platform.h>
#include <arch/irqstate.h>
#include <arch/io.h>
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

// Gives a reset or power-off that was just started time to happen, by reading
// the keyboard controller status __PORT_READS_PER_WAIT times.
static void
__WaitForReset(void)
{
    size_t status;

    for (size_t i = 0; i < __PORT_READS_PER_WAIT; i++) {
        if (ArchIoRead(DeviceIoPortBased, __KBC_COMMAND_PORT, 1, &status) != OS_EOK) {
            ERROR("ArchPlatformPower: reading port 0x%x failed while waiting for the reset", __KBC_COMMAND_PORT);
            return;
        }
    }
}

static oserr_t
__PowerOff(void)
{
#ifdef __OSCONFIG_ACPI_SUPPORT
    oserr_t oserr;
    uint8_t sleepTypeA;
    uint8_t sleepTypeB;

    if (AcpiAvailable() == ACPI_NOT_AVAILABLE) {
        ERROR("ArchPlatformPower: no ACPI, so the machine cannot be turned off");
        return OS_ENOTSUPPORTED;
    }

    // The SLP_TYP values of S5 come from \_S5, which is AML. deviced stores
    // them once after the namespace loads. Without them the machine can't be
    // turned off.
    oserr = AcpiSleepValuesGet(ACPI_STATE_S5, &sleepTypeA, &sleepTypeB);
    if (oserr != OS_EOK) {
        ERROR("ArchPlatformPower: the firmware gave no S5 sleep values (%u), so the machine cannot be turned off",
              oserr);
        return OS_ENOTSUPPORTED;
    }
    DEBUG("ArchPlatformPower: entering S5 with SLP_TYPa 0x%x, SLP_TYPb 0x%x", sleepTypeA, sleepTypeB);

    // deviced ran _PTS and turned off the ACPI events when it stopped the
    // drivers (docs/acpi-device-bus-design.md, D10). What is left are the
    // register writes, with interrupts disabled, as the caller halts this
    // core next.
    ArchIrqStateDisable();
    oserr = AcpiSleepStateEnter(ACPI_STATE_S5);
    if (oserr != OS_EOK) {
        ERROR("ArchPlatformPower: writing the S5 sleep registers failed: %u", oserr);
        return OS_EUNKNOWN;
    }

    // The machine turns off a moment after SLP_EN is written.
    __WaitForReset();
    ERROR("ArchPlatformPower: the S5 sleep registers were written, but the machine is still on");
    return OS_EUNKNOWN;
#else
    ERROR("ArchPlatformPower: ACPI is not built in, so the machine cannot be turned off");
    return OS_ENOTSUPPORTED;
#endif
}

// Selects a hard reset in the reset control register, then starts it.
static oserr_t
__ResetThroughControlRegister(void)
{
    oserr_t oserr;

    oserr = ArchIoWrite(DeviceIoPortBased, __RESET_CONTROL_PORT, 1, __RESET_CONTROL_HARD);
    if (oserr != OS_EOK) {
        WARNING("ArchPlatformPower: selecting a hard reset at port 0x%x failed: %u", __RESET_CONTROL_PORT, oserr);
        return oserr;
    }
    oserr = ArchIoWrite(DeviceIoPortBased, __RESET_CONTROL_PORT, 1, __RESET_CONTROL_HARD | __RESET_CONTROL_START);
    if (oserr != OS_EOK) {
        WARNING("ArchPlatformPower: starting the reset at port 0x%x failed: %u", __RESET_CONTROL_PORT, oserr);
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
        // The reset register comes from the kernel's FADT copy. OS_ENOENT
        // means the FADT describes none.
        oserr = AcpiResetRegisterWrite();
        if (oserr == OS_ENOENT) {
            WARNING("ArchPlatformPower: the FADT has no reset register");
        } else if (oserr != OS_EOK) {
            WARNING("ArchPlatformPower: the ACPI reset failed: %u", oserr);
        } else {
            __WaitForReset();
            WARNING("ArchPlatformPower: the ACPI reset did not reset the machine");
        }
    }
#endif

    ArchIrqStateDisable();
    oserr = __ResetThroughControlRegister();
    if (oserr == OS_EOK) {
        __WaitForReset();
        WARNING("ArchPlatformPower: the reset control register did not reset the machine");
    }

    // Wait for the keyboard controller to take commands, then pulse reset.
    status = __KBC_STATUS_INPUT_FULL;
    for (size_t i = 0; i < __PORT_READS_PER_WAIT && (status & __KBC_STATUS_INPUT_FULL); i++) {
        oserr = ArchIoRead(DeviceIoPortBased, __KBC_COMMAND_PORT, 1, &status);
        if (oserr != OS_EOK) {
            ERROR("ArchPlatformPower: reading the keyboard controller status failed: %u", oserr);
            return OS_EUNKNOWN;
        }
    }
    oserr = ArchIoWrite(DeviceIoPortBased, __KBC_COMMAND_PORT, 1, __KBC_PULSE_RESET);
    if (oserr != OS_EOK) {
        ERROR("ArchPlatformPower: writing the keyboard controller reset failed: %u", oserr);
        return OS_EUNKNOWN;
    }
    __WaitForReset();
    ERROR("ArchPlatformPower: the keyboard controller did not reset the machine");
    return OS_EUNKNOWN;
}

oserr_t
ArchPlatformPower(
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
