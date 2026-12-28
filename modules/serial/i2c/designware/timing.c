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
 * The timing of the clock line. See timing.h. The formulas are those of Linux v6.12,
 * drivers/i2c/busses/i2c-designware-common.c and -master.c.
 */

#include <ddk/devices/acpi-evaluate.h>
#include <ddk/utils.h>
#include <stdlib.h>

#include "registers.h"
#include "timing.h"

// The source clock of the I2C functions of the Cannon Lake PCH-H (cnl_i2c_info in
// drivers/mfd/intel-lpss-pci.c). A PCI ID with another clock needs a table here.
#define __SOURCE_KHZ 216000U

// The time the data line stays after the clock falls (spt_i2c_properties there).
#define __HOLD_NS 230U

// The time that the clock and the data line need to fall. Linux takes it when firmware
// gives none (i2c_dw_set_timings_master).
#define __FALL_NS 300U

// Nanoseconds times kHz per cycle.
#define __NS_KHZ 1000000U

// The largest count that the registers of the clock line hold.
#define __COUNT_MAXIMUM 0xFFFFU

// FMCN and SSCN return three integers.
#define __METHOD_VALUES 3U

/**
 * @brief The times of a speed in the I2C specification, and its method.
 */
struct __SpeedTimes {
    uint32_t    Hz;
    uint32_t    HighNs;
    uint32_t    LowNs;
    const char* Method;
};

static const struct __SpeedTimes g_speeds[] = {
    [DESIGNWARE_SPEED_STANDARD] = { 100000U, 4000U, 4700U, "SSCN" },
    [DESIGNWARE_SPEED_FAST]     = { 400000U, 600U,  1300U, "FMCN" }
};

// Turns a time into cycles of the source clock, rounded to the nearest one.
static uint32_t
__Cycles(
    _In_ uint32_t nanoseconds)
{
    return (uint32_t)(((uint64_t)__SOURCE_KHZ * nanoseconds + __NS_KHZ / 2U) / __NS_KHZ);
}

uint32_t
DesignwareSpeedHz(
    _In_ enum DesignwareSpeed speed)
{
    return g_speeds[speed].Hz;
}

const char*
DesignwareSpeedMethod(
    _In_ enum DesignwareSpeed speed)
{
    return g_speeds[speed].Method;
}

void
DesignwareTimingCompute(
    _In_  enum DesignwareSpeed speed,
    _Out_ DesignwareTiming_t*  timing)
{
    timing->Speed = speed;
    timing->Source = DESIGNWARE_TIMING_COMPUTED;
    // The core adds 3 cycles to the high time (i2c_dw_scl_hcnt) and 1 to the low time
    // (i2c_dw_scl_lcnt).
    timing->High = __Cycles(g_speeds[speed].HighNs + __FALL_NS) - 3U;
    timing->Low = __Cycles(g_speeds[speed].LowNs + __FALL_NS) - 1U;
    timing->Hold = __Cycles(__HOLD_NS);
}

// Reads the package of a timing method.
static oserr_t
__ReadPackage(
    _In_  const DeviceAcpiValue_t* package,
    _Out_ uint32_t                 values[__METHOD_VALUES])
{
    DeviceAcpiValue_t element;
    uint64_t          value;
    oserr_t           status;

    if (package->Type != DEVICE_ACPI_VALUE_PACKAGE || package->Length != __METHOD_VALUES) {
        return OS_EPROTOCOL;
    }

    for (uint32_t i = 0; i < __METHOD_VALUES; i++) {
        status = DeviceAcpiValueElement(package, i, &element);
        if (status != OS_EOK) {
            return OS_EPROTOCOL;
        }
        status = DeviceAcpiValueInteger(&element, &value);
        if (status != OS_EOK || value > UINT32_MAX) {
            return OS_EPROTOCOL;
        }
        values[i] = (uint32_t)value;
    }

    // Linux cuts a count to 16 bits. Such a count can't be right.
    if (values[0] > __COUNT_MAXIMUM || values[1] > __COUNT_MAXIMUM || values[2] > DW_HOLD_MASK) {
        return OS_EPROTOCOL;
    }
    return OS_EOK;
}

oserr_t
DesignwareTimingQuery(
    _In_  uuid_t               deviceId,
    _In_  const char*          name,
    _In_  enum DesignwareSpeed speed,
    _Out_ DesignwareTiming_t*  timing)
{
    DeviceAcpiCall_t* call;
    DeviceAcpiValue_t package;
    uint32_t          values[__METHOD_VALUES];
    oserr_t           status;

    DesignwareTimingCompute(speed, timing);

    // The request is about 1 KiB, too much for the stack of the start job.
    call = malloc(sizeof(DeviceAcpiCall_t));
    if (call == NULL) {
        ERROR("designware-i2c: %s: no memory to evaluate %s", name, g_speeds[speed].Method);
        return OS_EOOM;
    }

    status = DeviceAcpiCallInitialize(call, g_speeds[speed].Method);
    if (status == OS_EOK) {
        status = DeviceAcpiEvaluate(deviceId, call, &package);
    }
    if (status == OS_EOK) {
        status = __ReadPackage(&package, values);
    }
    free(call);

    // A function without a node or a node without the method is normal.
    if (status != OS_EOK) {
        if (status != OS_ENOENT) {
            DEBUG("designware-i2c: %s: %s gave no usable timing (%u), it is computed", name,
                  g_speeds[speed].Method, status);
        }
        return OS_EOK;
    }

    // As in Linux, the two counts are only used together, and the hold time on its own
    // (i2c_dw_set_timings_master, dw_i2c_plat_probe).
    if (values[0] != 0 && values[1] != 0) {
        timing->High = values[0];
        timing->Low = values[1];
        timing->Source = DESIGNWARE_TIMING_FIRMWARE;
    }
    if (values[2] != 0) {
        timing->Hold = values[2];
    }
    return OS_EOK;
}
