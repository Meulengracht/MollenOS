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
 * deviced's part of a system shutdown (sys_device shutdown). The power
 * service asks for it after filed has unmounted every filesystem, and before
 * the machine is turned off. See shutdown.h for the order the drivers are
 * stopped in, and docs/system-shutdown-design.md, step 2.
 *
 * The order is worked out once, before the first driver is asked:
 * 1. Copy the started drivers (DmDriversListStarted). Drivers that start
 *    later are not asked, and DmDriversShutdownBegin keeps new ones from
 *    starting.
 * 2. Fill a table of which driver must stop before which. Row a, column b is
 *    set when driver a must stop before driver b.
 * 3. Pick the drivers one at a time. A driver may go when no driver that
 *    must stop before it is still waiting.
 *
 * For a power-off, the firmware's _PTS method runs after the last driver,
 * when deviced runs the AML interpreter (docs/acpi-device-bus-design.md,
 * D10). It may touch hardware that the drivers used, so it comes last.
 */

#include <ddk/service/caller.h>
#include <os/syslog.h>
#include <gracht/link/vali.h>
#include <internal/_utils.h>
#include <os/types/capabilities.h>
#include <stdlib.h>

#include <dependency/controller/controller.h>
#include <dependency/owners.h>
#include <ddk/service/request_wait.h>
#include <time-point.h>
#ifdef __OSCONFIG_ACPI_SUPPORT
#include <firmware/acpi/namespace.h>
#endif

#include "device-private.h"
#include "drivers-private.h"
#include "shutdown.h"

#include <ctt_driver_service_client.h>

/**
 * @brief Whether a driver works as a GPIO or clock controller for other
 * devices. Such a driver stops after the ordinary ones.
 */
enum __StopKind {
    __StopOrdinary = 0,
    __StopController
};

/**
 * @brief Where one driver is in the shutdown.
 */
enum __StopState {
    // The driver has not been asked yet.
    __StopWaiting = 0,
    // The driver answered, ran out of time or was skipped for lack of time.
    __StopFinished
};

struct __StopEntry {
    const struct DmStartedDriver* Driver;
    enum __StopKind               Kind;
    enum __StopState              State;
};

/**
 * @brief The drivers to stop, and the order between them.
 * Before holds Count rows of Count entries. Before[a * Count + b] is nonzero
 * when driver a must stop before driver b. Before is NULL when the table
 * could not be allocated, and the drivers are then stopped in reverse start
 * order.
 */
struct __StopPlan {
    struct __StopEntry* Entries;
    uint32_t            Count;
    uint8_t*            Before;
};

static uint32_t
__FindEntry(
    _In_ const struct __StopPlan* plan,
    _In_ uuid_t                   handle)
{
    for (uint32_t i = 0; i < plan->Count; i++) {
        if (plan->Entries[i].Driver->Handle == handle) {
            return i;
        }
    }
    return plan->Count;
}

// Called by DmDevicesDriverLinks with the registry lock held. A driver that
// is not in the copy has started after it, and is not asked to stop.
static void
__AddParentLink(
    _In_ void*  context,
    _In_ uuid_t driverHandle,
    _In_ uuid_t parentDriverHandle)
{
    struct __StopPlan* plan = context;
    uint32_t           lower;
    uint32_t           upper;

    lower = __FindEntry(plan, driverHandle);
    upper = __FindEntry(plan, parentDriverHandle);
    if (lower == plan->Count || upper == plan->Count) {
        return;
    }
    plan->Before[lower * plan->Count + upper] = 1;
}

static void
__FindControllers(
    _In_ struct __StopPlan* plan)
{
    DmDependencyLock();
    for (uint32_t i = 0; i < plan->Count; i++) {
        if (DmControllerServedBy(plan->Entries[i].Driver->Handle)) {
            plan->Entries[i].Kind = __StopController;
        }
    }
    DmDependencyUnlock();
}

// An ordinary driver goes before each controller driver, unless the
// controller's device is below one of the ordinary driver's devices. The
// parent links hold every device above a device, so one check is enough.
static void
__AddControllerLinks(
    _In_ struct __StopPlan* plan)
{
    for (uint32_t a = 0; a < plan->Count; a++) {
        if (plan->Entries[a].Kind != __StopOrdinary) {
            continue;
        }

        for (uint32_t c = 0; c < plan->Count; c++) {
            if (plan->Entries[c].Kind != __StopController) {
                continue;
            }
            if (plan->Before[c * plan->Count + a]) {
                continue;
            }
            plan->Before[a * plan->Count + c] = 1;
        }
    }
}

// A driver may go when no waiting driver must stop before it.
static int
__MayStop(
    _In_ const struct __StopPlan* plan,
    _In_ uint32_t                 index)
{
    if (plan->Before == NULL) {
        return 1;
    }

    for (uint32_t other = 0; other < plan->Count; other++) {
        if (other == index || plan->Entries[other].State != __StopWaiting) {
            continue;
        }
        if (plan->Before[other * plan->Count + index]) {
            return 0;
        }
    }
    return 1;
}

// Picks the next driver to stop. Between drivers that may go, the one that
// started last goes first. Returns plan->Count when every driver is finished.
static uint32_t
__NextDriver(
    _In_ const struct __StopPlan* plan)
{
    uint32_t last = plan->Count;

    for (uint32_t i = plan->Count; i > 0; i--) {
        uint32_t index = i - 1;

        if (plan->Entries[index].State != __StopWaiting) {
            continue;
        }
        if (__MayStop(plan, index)) {
            return index;
        }
        if (last == plan->Count) {
            last = index;
        }
    }

    // Each waiting driver waits for another one, so the links form a loop.
    // The registry never builds one through parents alone. The last started
    // of them goes, so the shutdown goes on.
    if (last != plan->Count) {
        WARNING("DmShutdown: the drivers wait for each other in a loop, driver %u goes first",
                plan->Entries[last].Driver->Id);
    }
    return last;
}

static oserr_t
__StopDriver(
    _In_ const struct DmStartedDriver* driver,
    _In_ const struct timespec*        totalDeadline)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(driver->Handle);
    struct timespec          deadline;
    oserr_t                  result;
    oserr_t                  status;
    int                      sent;
    int                      decoded;

    if (DmTimeFromNow((uint64_t)DM_SHUTDOWN_DRIVER_LIMIT_MS * DM_USEC_PER_MSEC, &deadline) != TIME_MONOTONIC) {
        ERROR("__StopDriver: driver %u could not read the clock", driver->Id);
        return OS_EUNKNOWN;
    }
    if (DmTimeBefore(totalDeadline, &deadline)) {
        deadline = *totalDeadline;
    }

    sent = ctt_driver_stop(GetGrachtClient(), &msg.base);
    if (sent != 0) {
        WARNING("__StopDriver: the stop request to driver %u could not be sent (%i)", driver->Id, sent);
        return OS_ECONNABORTED;
    }

    status = RequestWait(&msg.base, "driver stop", &deadline, DM_SHUTDOWN_POLL_MS);
    if (status != OS_EOK) {
        return status;
    }

    decoded = ctt_driver_stop_result(GetGrachtClient(), &msg.base, &result);
    if (decoded != 0) {
        ERROR("__StopDriver: the answer of driver %u could not be decoded (%i)", driver->Id, decoded);
        return OS_EPROTOCOL;
    }
    return result;
}

// Asks one driver, unless no time is left. Returns the result for the answer
// of DmShutdown.
static oserr_t
__StopNext(
    _In_ const struct DmStartedDriver* driver,
    _In_ const struct timespec*        totalDeadline)
{
    struct timespec now;
    oserr_t         oserr;

    if (timespec_get(&now, TIME_MONOTONIC) != TIME_MONOTONIC) {
        ERROR("DmShutdown: driver %u (%ms) is not asked, the clock could not be read",
              driver->Id, driver->Path);
        return OS_EUNKNOWN;
    }

    if (!DmTimeBefore(&now, totalDeadline)) {
        WARNING("DmShutdown: driver %u (%ms) is not asked, the %u ms for all drivers have passed",
                driver->Id, driver->Path, (uint32_t)DM_SHUTDOWN_TOTAL_LIMIT_MS);
        return OS_ETIMEOUT;
    }

    NOTICE("DmShutdown: stopping driver %u (%ms)", driver->Id, driver->Path);
    oserr = __StopDriver(driver, totalDeadline);
    if (oserr != OS_EOK) {
        WARNING("DmShutdown: driver %u (%ms) did not stop: %u", driver->Id, driver->Path, oserr);
    } else {
        NOTICE("DmShutdown: driver %u (%ms) stopped", driver->Id, driver->Path);
    }
    return oserr;
}

static oserr_t
__StopDrivers(
    _In_ const struct timespec* totalDeadline)
{
    struct DmStartedDriver* drivers;
    struct __StopPlan       plan = { NULL, 0, NULL };
    oserr_t                 firstError = OS_EOK;
    oserr_t                 oserr;
    uint32_t                count;
    uint32_t                index;

    oserr = DmDriversListStarted(&drivers, &count);
    if (oserr != OS_EOK) {
        ERROR("DmShutdown: the started drivers could not be listed: %u", oserr);
        return oserr;
    }
    if (count == 0) {
        return OS_EOK;
    }

    plan.Entries = calloc(count, sizeof(struct __StopEntry));
    if (plan.Entries == NULL) {
        ERROR("DmShutdown: no memory for the list of %u drivers", count);
        free(drivers);
        return OS_EOOM;
    }
    plan.Count = count;
    for (uint32_t i = 0; i < count; i++) {
        plan.Entries[i].Driver = &drivers[i];
        plan.Entries[i].Kind = __StopOrdinary;
        plan.Entries[i].State = __StopWaiting;
    }

    // Without the table the drivers still stop, in reverse start order. That
    // order puts most children before their parents, as a parent's driver
    // usually starts first.
    plan.Before = calloc((size_t)count * count, sizeof(uint8_t));
    if (plan.Before == NULL) {
        ERROR("DmShutdown: no memory for the order of %u drivers, they stop in reverse start order",
              count);
        firstError = OS_EOOM;
    } else {
        DmDevicesDriverLinks(__AddParentLink, &plan);
        __FindControllers(&plan);
        __AddControllerLinks(&plan);
    }

    for (index = __NextDriver(&plan); index != plan.Count; index = __NextDriver(&plan)) {
        oserr = __StopNext(plan.Entries[index].Driver, totalDeadline);
        if (oserr != OS_EOK && firstError == OS_EOK) {
            firstError = oserr;
        }
        plan.Entries[index].State = __StopFinished;
    }

    free(plan.Before);
    free(plan.Entries);
    free(drivers);
    return firstError;
}

// Prepares the firmware for a power-off. Only the AML interpreter has
// something to do (_PTS and the ACPI events), so builds without ACPI prepare
// nothing.
static oserr_t
__PreparePowerOff(void)
{
#ifdef __OSCONFIG_ACPI_SUPPORT
    oserr_t oserr;

    // A _PTS that outlasts its deadline keeps running on the AML thread.
    // The power-off goes on without waiting for it.
    oserr = AcpiNamespacePowerOffPrepare();
    if (oserr == OS_ETIMEOUT) {
        ERROR("DmShutdown: _PTS did not finish in time, the power-off goes on without it");
    } else if (oserr != OS_EOK) {
        ERROR("DmShutdown: preparing the ACPI power-off failed: %u", oserr);
    }
    return oserr;
#else
    return OS_EOK;
#endif
}

oserr_t
DmShutdown(
    _In_ const struct gracht_security_context* caller,
    _In_ unsigned int                          kind)
{
    struct timespec      totalDeadline;
    enum DmShutdownState found;
    oserr_t              firstError;
    oserr_t              oserr;

    if (!ServiceCallerHasCapabilities(caller, CAPABILITY_POWER_CONTROL)) {
        WARNING("DmShutdown: refused a caller without the power-control capability");
        return OS_EPERMISSIONS;
    }

    if (kind != OSSYSTEMPOWER_OFF && kind != OSSYSTEMPOWER_REBOOT) {
        WARNING("DmShutdown: refused a shutdown of unknown kind %u", kind);
        return OS_EINVALPARAMS;
    }

    // Only the first request runs the shutdown. From here on, no driver is
    // started.
    found = DmDriversShutdownBegin();
    if (found == DmShutdownRunning) {
        return OS_EBUSY;
    }
    if (found == DmShutdownDone) {
        return OS_EOK;
    }

    WARNING("DmShutdown: stopping every started driver");
    if (DmTimeFromNow((uint64_t)DM_SHUTDOWN_TOTAL_LIMIT_MS * DM_USEC_PER_MSEC, &totalDeadline) != TIME_MONOTONIC) {
        ERROR("DmShutdown: the clock could not be read, no driver is asked to stop");
        firstError = OS_EUNKNOWN;
    } else {
        firstError = __StopDrivers(&totalDeadline);
    }

    if (kind == OSSYSTEMPOWER_OFF) {
        oserr = __PreparePowerOff();
        if (firstError == OS_EOK) {
            firstError = oserr;
        }
    }

    DmDriversShutdownDone();
    WARNING("DmShutdown: every started driver was asked to stop: %u", firstError);
    return firstError;
}
