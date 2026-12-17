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
 * GENI I2C bus timing. Decision I11 of docs/acpi-input-design.md takes the bus
 * speed from the controller's CLKD package, which the ACPI bus reads in its
 * walk and hands over with OSIOCTLREQUEST_DEVICE_CONNECTIONS (stage N3).
 * Every controller runs at 400 kHz, the speed every I2C device of the
 * Zenbook's DSDT asks for. A controller without a 400 kHz row in CLKD runs
 * with the 400 kHz row of Linux's table instead (I11, option b).
 */

#include <ddk/devices/connections.h>
#include <ddk/utils.h>

#include "geni-i2c.h"

// The bus speed of every controller, in kHz.
#define __FAST_MODE_KHZ 400U

// The 400 kHz row of Linux's geni_i2c_clk_map_19p2mhz
// (drivers/i2c/busses/i2c-qcom-geni.c): divider 2, SCL high 5, low 11, whole
// period 22 cycles of the divided 9.6 MHz clock. Each engine's PEP0 package
// names a 19.2 MHz engine clock. The CLKD row of \_SB.IC20 for 400 kHz has
// divider 2, high 5, low 12, period 24, and that of \_SB.I2C1 high 3, low 10,
// period 22. Either way the bus runs at about 400 kHz.
#define __LINUX_DIVIDER  2U
#define __LINUX_HIGH     5U
#define __LINUX_LOW      11U
#define __LINUX_CYCLE    22U

oserr_t
GeniTimingQuery(
    _In_  uuid_t        deviceId,
    _In_  const char*   path,
    _Out_ GeniTiming_t* timing)
{
    struct DeviceConnectionsRequest answer;
    GeniTiming_t                    candidate;
    uint32_t                        i;
    oserr_t                         status;

    timing->BusHz = __FAST_MODE_KHZ * 1000U;
    timing->ClockDivider = __LINUX_DIVIDER;
    timing->HighCount = __LINUX_HIGH;
    timing->LowCount = __LINUX_LOW;
    timing->CycleCount = __LINUX_CYCLE;
    timing->Source = GENI_TIMING_TABLE;

    // A bus without connections has no CLKD to give. Any other error is the
    // bus failing to answer, which fails the start.
    status = DeviceConnectionsQuery(deviceId, DEVICE_CONNECTIONS_DEVICE, &answer);
    if (status == OS_ENOTSUPPORTED) {
        return OS_EOK;
    }
    if (status != OS_EOK) {
        return status;
    }

    if (!(answer.Flags & DEVICE_CONNECTIONS_I2C_CLOCKS)) {
        return OS_EOK;
    }

    // The first row for 400 kHz decides. A row whose counts do not fit the
    // engine's fields is not used, so the controller keeps Linux's row
    // rather than failing its start. Either case gives one debug line.
    for (i = 0; i < answer.I2cClockCount && i < DEVICE_CONNECTIONS_MAX_I2C_CLOCKS; i++) {
        if (answer.I2cClocks[i].BusKhz == __FAST_MODE_KHZ) {
            candidate = *timing;
            candidate.ClockDivider = answer.I2cClocks[i].Divider;
            candidate.HighCount = answer.I2cClocks[i].High;
            candidate.LowCount = answer.I2cClocks[i].Low;
            candidate.CycleCount = answer.I2cClocks[i].Cycle;
            candidate.Source = GENI_TIMING_CLKD;
            if (GeniTimingValid(&candidate)) {
                *timing = candidate;
                return OS_EOK;
            }
            DEBUG("geni-i2c: %s: the CLKD row for 400 kHz does not fit the engine (divider %u, cycle %u, "
                  "high %u, low %u), Linux's row is used", path, candidate.ClockDivider, candidate.CycleCount,
                  candidate.HighCount, candidate.LowCount);
            return OS_EOK;
        }
    }
    DEBUG("geni-i2c: %s: CLKD has no row for 400 kHz (%u rows), Linux's row is used", path,
          answer.I2cClockCount);
    return OS_EOK;
}
