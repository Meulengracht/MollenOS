/**
 * Copyright 2017, Philip Meulengracht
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
 * x86 Common Timer Interface
 * - Contains shared x86 timer routines
 */

#define __TRACE

#include <firmware/acpi/acpi.h>
#include <firmware/acpi/tables.h>
#include <arch/platform.h>
#include <x86/apic.h>
#include <x86/cpu.h>
#include "cmos.h"
#include "pit.h"
#include "tsc.h"
#include <debug.h>
#include <component/timer.h>

oserr_t
TimersDiscover(void)
{
    const ACPI_TABLE_FADT* fadt;
    oserr_t                osStatus;
    int                    rtcAvailable = 1;
    
    TRACE("TimersDiscover()");

    // The FADT boot flags say whether the machine has a CMOS RTC.
    if (AcpiAvailable() == ACPI_AVAILABLE) {
        osStatus = AcpiTableGetFadt(&fadt);
        if (osStatus == OS_EOK && (fadt->BootFlags & ACPI_FADT_NO_CMOS_RTC)) {
            WARNING("TimersDiscover RTC is not available on this platform");
            rtcAvailable = 0;
        } else if (osStatus != OS_EOK && osStatus != OS_ENOENT) {
            WARNING("TimersDiscover reading the FADT copy failed: %u", osStatus);
        }
    }

    // we use the RTC primarily if it's available, for both calibration stage and
    // the time-keeping.
    osStatus = CmosInitialize(rtcAvailable);
    if (osStatus != OS_EOK) {
        WARNING("TimersDiscover failed to initialize the CMOS or RTC");
    }

    // if the RTC should not be available, then we must resort to the PIT if that is available.
    // otherwise, we require the HPET to be available.
    osStatus = PitInitialize(rtcAvailable);
    if (osStatus != OS_EOK) {
        WARNING("TimersDiscover failed to initialize the PIT");
    }
    return osStatus;
}

oserr_t
ArchPlatformInitializeTimers(void)
{
    UInteger64_t frequency;
    oserr_t      oserr;

    // Activate fixed system timers
    oserr = TimersDiscover();
    if (oserr != OS_EOK) {
        return oserr;
    }

    // Calibration needs a running reference even when HPET is absent.
    // Registration alone does not select the RTC/PIT as the system clock.
    SystemTimerRefreshTimers();
    SystemTimerGetClockFrequency(&frequency);
    if (frequency.QuadPart == 0) {
        ERROR("ArchPlatformInitializeTimers no calibration clock available");
        return OS_ENOTSUPPORTED;
    }

    // Calibrate the TSC
    TscInitialize();
    
    // Calibrate the Local Apic Timer
    ApicTimerInitialize();

    // Selection disables an IRQ reference only if a counter replaces it.
    // Otherwise it must keep running, with its tick count intact.
    SystemTimerRefreshTimers();
    return OS_EOK;
}
