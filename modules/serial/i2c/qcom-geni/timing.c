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
 * speed from the controller's CLKD package. The driver evaluates CLKD of its
 * own device through deviced (OSIOCTLREQUEST_ACPI_EVALUATE, which replaced
 * the read in the bus's walk on 2026-12-21) and reads the rows itself. Every
 * controller runs at 400 kHz, the speed every I2C device of the Zenbook's
 * DSDT asks for. A controller without a usable 400 kHz row in CLKD runs with
 * the 400 kHz row of Linux's table instead (I11, option b). The evaluation
 * runs in the start, before the driver reads any register of the engine.
 */

#include <ddk/devices/acpi-evaluate.h>
#include <ddk/utils.h>
#include <stdlib.h>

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

// One CLKD row, as the Asus Zenbook A16 has it: a package of seven integers.
// The first is 0 in every row there and its meaning is not known, so it is
// not used. Then the source clock in kHz (19200), the bus speed in kHz (100,
// 400, 1000), the clock divider and the cycle, high and low counts of SCL,
// the fields of Linux's geni_i2c_clk_map for a 19.2 MHz source. A row of
// zeroes ends the table. These are the rules the bus's walk read CLKD with
// (docs/acpi-input-design.md, "The form of CLKD").
#define __CLKD_FIELDS      7U
#define __CLKD_SOURCE_KHZ  1U
#define __CLKD_BUS_KHZ     2U
#define __CLKD_DIVIDER     3U
#define __CLKD_CYCLE       4U
#define __CLKD_HIGH        5U
#define __CLKD_LOW         6U

// What bounds the table is the size of deviced's answer (1024 bytes): the
// package takes 8 bytes and each row of seven integers 120, so at most 8
// entries fit, which is 7 rows and the row of zeroes. The Zenbook's CLKD has
// 3 rows and the row of zeroes. deviced refuses a larger CLKD
// (OS_ENOTSUPPORTED), and the defaults apply. The array below has room for
// every row an answer can hold, so the check in __ReadTable only guards it.
#define __CLKD_MAX_ROWS 8U

/**
 * @brief The six known values of one CLKD row.
 */
struct __ClkdRow {
    uint32_t SourceKhz;
    uint32_t BusKhz;
    uint32_t Divider;
    uint32_t Cycle;
    uint32_t High;
    uint32_t Low;
};

// Reads one CLKD row: a package of seven integers, each at most 32 bits.
// Returns OS_EOK, or OS_EPROTOCOL for a row of another form.
static oserr_t
__ReadRow(
    _In_  const DeviceAcpiValue_t* package,
    _Out_ struct __ClkdRow*        row)
{
    DeviceAcpiValue_t element;
    uint32_t          fields[__CLKD_FIELDS];
    uint64_t          value;
    oserr_t           status;

    if (package->Type != DEVICE_ACPI_VALUE_PACKAGE || package->Length != __CLKD_FIELDS) {
        return OS_EPROTOCOL;
    }

    for (uint32_t i = 0; i < __CLKD_FIELDS; i++) {
        status = DeviceAcpiValueElement(package, i, &element);
        if (status != OS_EOK) {
            return OS_EPROTOCOL;
        }
        status = DeviceAcpiValueInteger(&element, &value);
        if (status != OS_EOK || value > UINT32_MAX) {
            return OS_EPROTOCOL;
        }
        fields[i] = (uint32_t)value;
    }

    row->SourceKhz = fields[__CLKD_SOURCE_KHZ];
    row->BusKhz = fields[__CLKD_BUS_KHZ];
    row->Divider = fields[__CLKD_DIVIDER];
    row->Cycle = fields[__CLKD_CYCLE];
    row->High = fields[__CLKD_HIGH];
    row->Low = fields[__CLKD_LOW];
    return OS_EOK;
}

/**
 * @brief Reads the rows of a CLKD package up to the row of zeroes, which is
 * not kept. The array guard __CLKD_MAX_ROWS is above what an answer holds,
 * and a row past it would only give one debug line.
 *
 * @param path  The controller's path, for the log.
 * @param table The result of CLKD.
 * @param rows  Receives the rows.
 * @param count Receives the number of rows.
 * @return OS_EOK, or OS_EPROTOCOL when CLKD is no package of such rows or
 *         has no row before the row of zeroes.
 */
static oserr_t
__ReadTable(
    _In_  const char*              path,
    _In_  const DeviceAcpiValue_t* table,
    _Out_ struct __ClkdRow*        rows,
    _Out_ uint32_t*                count)
{
    DeviceAcpiValue_t element;
    struct __ClkdRow  row;
    uint32_t          kept = 0;
    oserr_t           status;

    *count = 0;
    if (table->Type != DEVICE_ACPI_VALUE_PACKAGE || table->Length == 0) {
        return OS_EPROTOCOL;
    }

    for (uint32_t i = 0; i < table->Length; i++) {
        status = DeviceAcpiValueElement(table, i, &element);
        if (status != OS_EOK) {
            return OS_EPROTOCOL;
        }
        status = __ReadRow(&element, &row);
        if (status != OS_EOK) {
            return status;
        }

        // The row of zeroes ends the table. It is checked before the count,
        // so a full table with its row of zeroes is no table that is too long.
        if (row.SourceKhz == 0 && row.BusKhz == 0) {
            break;
        }
        if (kept == __CLKD_MAX_ROWS) {
            DEBUG("geni-i2c: %s: CLKD has more than %u rows, the first %u are used", path, __CLKD_MAX_ROWS,
                  __CLKD_MAX_ROWS);
            break;
        }
        rows[kept] = row;
        kept++;
    }
    if (kept == 0) {
        return OS_EPROTOCOL;
    }
    *count = kept;
    return OS_EOK;
}

/**
 * @brief Evaluates CLKD of the controller's device and reads its rows.
 *
 * @param deviceId The controller's device.
 * @param path     Its path, for the log.
 * @param rows     Receives the rows.
 * @param count    Receives the number of rows, 0 when the defaults apply.
 * @return OS_EOK, also when the controller has no usable CLKD, which gives
 *         one debug line. The error of the request when deviced or the
 *         transport refused it, which fails the start.
 */
static oserr_t
__EvaluateClkd(
    _In_  uuid_t            deviceId,
    _In_  const char*       path,
    _Out_ struct __ClkdRow* rows,
    _Out_ uint32_t*         count)
{
    DeviceAcpiCall_t* call;
    DeviceAcpiValue_t table;
    oserr_t           status;

    *count = 0;

    // The request is about 1 KiB, too much for the stack of the start job.
    call = malloc(sizeof(DeviceAcpiCall_t));
    if (call == NULL) {
        ERROR("geni-i2c: %s: no memory to evaluate CLKD", path);
        return OS_EOOM;
    }

    status = DeviceAcpiCallInitialize(call, "CLKD");
    if (status == OS_EOK) {
        status = DeviceAcpiEvaluate(deviceId, call, &table);
    }

    // What deviced answers about CLKD itself keeps Linux's row. Any other
    // error means deviced or the transport refused the request, as the
    // connections request before it, and the start fails.
    switch (status) {
        case OS_EOK:
            status = __ReadTable(path, &table, rows, count);
            if (status != OS_EOK) {
                DEBUG("geni-i2c: %s: CLKD is no table of rows of seven integers, Linux's row is used", path);
                status = OS_EOK;
            }
            break;
        case OS_ENOENT:
            DEBUG("geni-i2c: %s: the device has no CLKD, Linux's row is used", path);
            status = OS_EOK;
            break;
        case OS_EDEVFAULT:
        case OS_ENOTSUPPORTED:
        case OS_ETIMEOUT:
        case OS_EBUSY:
            DEBUG("geni-i2c: %s: evaluating CLKD gave no table (%u), Linux's row is used", path, status);
            status = OS_EOK;
            break;
        default:
            break;
    }
    free(call);
    return status;
}

oserr_t
GeniTimingQuery(
    _In_  uuid_t        deviceId,
    _In_  const char*   path,
    _Out_ GeniTiming_t* timing)
{
    struct __ClkdRow rows[__CLKD_MAX_ROWS];
    GeniTiming_t     candidate;
    uint32_t         count;
    oserr_t          status;

    timing->BusHz = __FAST_MODE_KHZ * 1000U;
    timing->ClockDivider = __LINUX_DIVIDER;
    timing->HighCount = __LINUX_HIGH;
    timing->LowCount = __LINUX_LOW;
    timing->CycleCount = __LINUX_CYCLE;
    timing->Source = GENI_TIMING_TABLE;

    status = __EvaluateClkd(deviceId, path, rows, &count);
    if (status != OS_EOK || count == 0) {
        return status;
    }

    // The first row for 400 kHz decides. A row whose counts do not fit the
    // engine's fields is not used, so the controller keeps Linux's row
    // rather than failing its start. Either case gives one debug line.
    for (uint32_t i = 0; i < count; i++) {
        if (rows[i].BusKhz == __FAST_MODE_KHZ) {
            candidate = *timing;
            candidate.ClockDivider = rows[i].Divider;
            candidate.HighCount = rows[i].High;
            candidate.LowCount = rows[i].Low;
            candidate.CycleCount = rows[i].Cycle;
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
    DEBUG("geni-i2c: %s: CLKD has no row for 400 kHz (%u rows), Linux's row is used", path, count);
    return OS_EOK;
}
