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
 * The \_S5 values and the S5 preparation in deviced. See sleep.h.
 */

#include <ddk/firmware/firmware.h>
#include <firmware/acpi/acpica.h>
#include <firmware/acpi/ec.h>
#include <firmware/acpi/events.h>
#include <firmware/acpi/namespace.h>
#include <firmware/acpi/sleep.h>
#include <os/syslog.h>

/**
 * What happened to the \_S5 values. Only values the kernel took make a
 * power-off possible, and only then does the preparation run.
 */
enum __SleepValuesState {
    // AcpiSleepValuesHandOver has not run.
    __SleepValuesNotRead,
    // The platform enters no sleep state through ACPI registers.
    __SleepValuesNotUsed,
    // \_S5 is missing or malformed.
    __SleepValuesMissing,
    // The kernel refused the values.
    __SleepValuesRefused,
    // The kernel took the values.
    __SleepValuesGiven
};

static enum __SleepValuesState g_sleepValues = __SleepValuesNotRead;

// A hardware-reduced FADT has no PM1 registers. S5 then needs both extended
// sleep registers, as ACPICA's AcpiHwExtendedSleep requires.
static int
__HasSleepRegisters(void)
{
    if (!AcpiGbl_ReducedHardware) {
        return 1;
    }
    return AcpiGbl_FADT.SleepControl.Address != 0 && AcpiGbl_FADT.SleepStatus.Address != 0;
}

void
AcpiSleepValuesHandOver(void)
{
    ACPI_STATUS acpiStatus;
    oserr_t     status;
    UINT8       sleepTypeA;
    UINT8       sleepTypeB;

    if (g_sleepValues != __SleepValuesNotRead) {
        return;
    }

    if (!__HasSleepRegisters()) {
        DEBUG("acpi: the FADT has no sleep registers, \\_S5 is not read");
        g_sleepValues = __SleepValuesNotUsed;
        return;
    }

    acpiStatus = AcpiGetSleepTypeData(ACPI_STATE_S5, &sleepTypeA, &sleepTypeB);
    if (acpiStatus == AE_NOT_FOUND) {
        WARNING("acpi: the firmware has no \\_S5, the machine can't be turned off");
        g_sleepValues = __SleepValuesMissing;
        return;
    }
    if (ACPI_FAILURE(acpiStatus)) {
        WARNING("acpi: \\_S5 can't be read (%s), the machine can't be turned off",
                AcpiFormatException(acpiStatus));
        g_sleepValues = __SleepValuesMissing;
        return;
    }

    status = FirmwareSleepValuesSet(ACPI_STATE_S5, sleepTypeA, sleepTypeB);
    if (status != OS_EOK) {
        ERROR("acpi: the kernel refused the \\_S5 values SLP_TYPa 0x%x, SLP_TYPb 0x%x: %u",
              sleepTypeA, sleepTypeB, status);
        g_sleepValues = __SleepValuesRefused;
        return;
    }

    DEBUG("acpi: \\_S5 values SLP_TYPa 0x%x, SLP_TYPb 0x%x given to the kernel", sleepTypeA, sleepTypeB);
    g_sleepValues = __SleepValuesGiven;
}

oserr_t
AcpiSleepPowerOffPrepare(void)
{
    ACPI_STATUS status;
    oserr_t     result = OS_EOK;

    if (g_sleepValues != __SleepValuesGiven) {
        DEBUG("acpi: S5 is not prepared, the kernel has no \\_S5 values (%u)", g_sleepValues);
        return OS_EOK;
    }

    // Runs _PTS(5) and _SST. They may sleep, which is fine on the AML thread
    // while the other CPUs still run.
    status = AcpiEnterSleepStatePrep(ACPI_STATE_S5);
    if (ACPI_FAILURE(status)) {
        ERROR("acpi: preparing S5 (_PTS) failed: %s", AcpiFormatException(status));
        result = OS_EUNKNOWN;
    }

    // No SCI may arrive while the kernel writes the sleep registers. A
    // hardware-reduced platform has no GPE blocks and no fixed events.
    if (AcpiGbl_ReducedHardware) {
        return result;
    }

    // The order:
    // 1. Wait until ACPICA's SCI handler and the GPE methods and notify work
    //    it queued are done. A GPE method that finishes enables its GPE
    //    again (AcpiEvFinishGpe), so it must not run after step 2.
    // 2. Disable every GPE and the fixed power button event.
    // 3. Clear the status of every fixed event.
    // Linux's acpi_power_off_prepare disables the GPEs first and then waits
    // (acpi_os_wait_events_complete), and leaves the fixed events as they
    // are. The kernel disables interrupts before its last write either way.
    AcpiOsWaitEventsComplete();
    AcpiEcStop();

    status = AcpiDisableAllGpes();
    if (ACPI_FAILURE(status)) {
        ERROR("acpi: disabling the GPEs before S5 failed: %s", AcpiFormatException(status));
        result = OS_EUNKNOWN;
    }

    // Logs its own failure.
    status = AcpiEventsStop();
    if (ACPI_FAILURE(status)) {
        result = OS_EUNKNOWN;
    }

    for (UINT32 event = 0; event <= ACPI_EVENT_MAX; event++) {
        status = AcpiClearEvent(event);
        if (ACPI_FAILURE(status)) {
            ERROR("acpi: clearing fixed event %u before S5 failed: %s", event, AcpiFormatException(status));
            result = OS_EUNKNOWN;
        }
    }

    if (result == OS_EOK) {
        DEBUG("acpi: S5 prepared, _PTS ran and the ACPI events are off");
    }
    return result;
}
