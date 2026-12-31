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
 * Asynchronous IPC publisher from deviced's ACPI battery/AC adapter driver
 * (power.c) to powerd (protocols/power.gr).
 *
 * Snapshots are copied into a dirty table guarded by a mutex and sent from a
 * cooperative job on deviced's main unit so the AML thread never blocks on IPC
 * or service lookup.
 */

#include <ddk/service/request_wait.h>
#include <firmware/acpi/power.h>
#include <gracht/link/vali.h>
#include <internal/_utils.h>
#include <os/services/lookup.h>
#include <os/syslog.h>
#include <os/usched/job.h>
#include <stdatomic.h>
#include <string.h>
#include <threads.h>
#include <time-point.h>

#include <sys_power_service_client.h>

// Wait parameters for powerd startup and individual report RPCs.
#define __POWER_SERVICE_WAIT_MS         30000U
#define __POWER_SERVICE_POLL_MS         50U
#define __POWER_REPORT_TIMEOUT_MS       5000U
#define __POWER_REPORT_POLL_MS          50U

enum __PowerIpcInitState {
    __PowerIpcUninitialized = 0,
    __PowerIpcInitializing,
    __PowerIpcReady,
    __PowerIpcFailed
};

enum __PowerIpcJobState {
    __PowerIpcIdle = 0,
    __PowerIpcScheduled
};

enum __PowerSlotState {
    __PowerSlotEmpty = 0,
    __PowerSlotDirty,
    __PowerSlotClean
};

struct __BatterySlot {
    enum __PowerSlotState      State;
    struct AcpiBatterySnapshot Snapshot;
};

struct __AcAdapterSlot {
    enum __PowerSlotState        State;
    struct AcpiAcAdapterSnapshot Snapshot;
};

static _Atomic(enum __PowerIpcInitState) g_initState = __PowerIpcUninitialized;
static mtx_t                             g_powerLock;
static enum __PowerIpcJobState           g_jobState = __PowerIpcIdle;
static struct __BatterySlot              g_batterySlots[ACPI_POWER_MAX_BATTERIES];
static struct __AcAdapterSlot            g_acSlots[ACPI_POWER_MAX_AC_ADAPTERS];

static int
__EnsureInitialized(void)
{
    enum __PowerIpcInitState expected = __PowerIpcUninitialized;
    enum __PowerIpcInitState state;
    int                      lockResult;

    state = atomic_load(&g_initState);
    if (state == __PowerIpcReady) {
        return 1;
    }
    if (state == __PowerIpcFailed) {
        return 0;
    }

    if (atomic_compare_exchange_strong(&g_initState, &expected, __PowerIpcInitializing)) {
        lockResult = mtx_init(&g_powerLock, mtx_plain);
        if (lockResult != thrd_success) {
            ERROR("acpi: power IPC lock init failed (%i)", lockResult);
            atomic_store(&g_initState, __PowerIpcFailed);
            return 0;
        }
        atomic_store(&g_initState, __PowerIpcReady);
        return 1;
    }

    // Another caller is initializing the lock. Wait briefly until it finishes.
    while ((state = atomic_load(&g_initState)) == __PowerIpcInitializing) {
        thrd_yield();
    }
    return state == __PowerIpcReady;
}

static enum sys_battery_presence
__ToProtocolPresence(
    _In_ enum AcpiBatteryPresence presence)
{
    return presence == AcpiBatteryPresent ?
        SYS_BATTERY_PRESENCE_PRESENT : SYS_BATTERY_PRESENCE_ABSENT;
}

static enum sys_battery_unit
__ToProtocolUnit(
    _In_ enum AcpiBatteryUnit unit)
{
    return unit == AcpiBatteryUnitMah ?
        SYS_BATTERY_UNIT_MAH : SYS_BATTERY_UNIT_MWH;
}

static enum sys_battery_technology
__ToProtocolTechnology(
    _In_ enum AcpiBatteryTechnology technology)
{
    return technology == AcpiBatteryTechSecondary ?
        SYS_BATTERY_TECHNOLOGY_SECONDARY : SYS_BATTERY_TECHNOLOGY_PRIMARY;
}

static enum sys_ac_adapter_state
__ToProtocolAcState(
    _In_ enum AcpiAcAdapterState state)
{
    switch (state) {
        case AcpiAcOffline: return SYS_AC_ADAPTER_STATE_OFFLINE;
        case AcpiAcOnline:  return SYS_AC_ADAPTER_STATE_ONLINE;
        default:            return SYS_AC_ADAPTER_STATE_UNKNOWN;
    }
}

// Cooperatively waits for powerd to register /service/power without blocking
// other jobs on deviced's main execution unit.
static uuid_t
__WaitForPowerService(void)
{
    struct timespec deadline;
    struct timespec wakeAt;
    struct timespec now;
    uuid_t          handle;
    int             status;

    handle = OSServiceGetPower();
    if (handle != UUID_INVALID) {
        return handle;
    }

    status = DmTimeFromNow((uint64_t)__POWER_SERVICE_WAIT_MS * DM_USEC_PER_MSEC, &deadline);
    if (status != TIME_MONOTONIC) {
        ERROR("acpi: reading monotonic clock for powerd wait failed (%i)", status);
        return UUID_INVALID;
    }

    for (;;) {
        status = DmTimeFromNow((uint64_t)__POWER_SERVICE_POLL_MS * DM_USEC_PER_MSEC, &wakeAt);
        if (status != TIME_MONOTONIC) {
            ERROR("acpi: reading monotonic clock for powerd poll failed (%i)", status);
            return UUID_INVALID;
        }
        status = usched_job_sleep(&wakeAt);
        if (status != 0) {
            ERROR("acpi: cooperative sleep while waiting for powerd failed (%i)", status);
            return UUID_INVALID;
        }

        handle = OSServiceGetPower();
        if (handle != UUID_INVALID) {
            return handle;
        }

        status = timespec_get(&now, TIME_MONOTONIC);
        if (status != TIME_MONOTONIC || !DmTimeBefore(&now, &deadline)) {
            WARNING("acpi: powerd did not appear within %u ms", __POWER_SERVICE_WAIT_MS);
            return UUID_INVALID;
        }
    }
}

static void
__SendBatteryReport(
    _In_ uuid_t                            powerHandle,
    _In_ const struct AcpiBatterySnapshot* snapshot)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(powerHandle);
    struct sys_battery_info  info;
    struct timespec          deadline;
    uint32_t                 assignedId = 0;
    oserr_t                  result = OS_EOK;
    oserr_t                  waitStatus;
    int                      status;

    sys_battery_info_init(&info);
    info.id = 0;
    info.name = (char*)snapshot->Path;
    info.presence = __ToProtocolPresence(snapshot->Presence);
    info.unit = __ToProtocolUnit(snapshot->Unit);
    info.technology = __ToProtocolTechnology(snapshot->Technology);
    info.state = snapshot->State;
    info.percentage = snapshot->Percentage;
    info.design_capacity = snapshot->DesignCapacity;
    info.last_full_capacity = snapshot->LastFullCapacity;
    info.design_voltage_mv = snapshot->DesignVoltageMv;
    info.warning_capacity = snapshot->WarningCapacity;
    info.low_capacity = snapshot->LowCapacity;
    info.cycle_count = snapshot->CycleCount;
    info.present_rate = snapshot->PresentRate;
    info.remaining_capacity = snapshot->RemainingCapacity;
    info.present_voltage_mv = snapshot->PresentVoltageMv;
    info.model = (char*)snapshot->Model;
    info.serial = (char*)snapshot->Serial;
    info.battery_type = (char*)snapshot->BatteryType;
    info.oem_info = (char*)snapshot->OemInfo;

    status = sys_power_report_battery(GetGrachtClient(), &msg.base, &info);
    if (status != 0) {
        WARNING("acpi: sending battery report for %s failed (%i)", snapshot->Path, status);
        return;
    }

    if (DmTimeFromNow((uint64_t)__POWER_REPORT_TIMEOUT_MS * DM_USEC_PER_MSEC, &deadline) != TIME_MONOTONIC) {
        ERROR("acpi: reading monotonic clock for battery report deadline failed");
        RequestAbandon(&msg.base, "powerd report_battery");
        return;
    }

    waitStatus = RequestWait(&msg.base, "powerd report_battery", &deadline, __POWER_REPORT_POLL_MS);
    if (waitStatus != OS_EOK) {
        WARNING("acpi: battery report for %s did not complete (%u)", snapshot->Path, waitStatus);
        return;
    }

    status = sys_power_report_battery_result(GetGrachtClient(), &msg.base, &result, &assignedId);
    if (status != 0) {
        WARNING("acpi: decoding battery report response for %s failed (%i)", snapshot->Path, status);
        return;
    }
    if (result != OS_EOK) {
        WARNING("acpi: powerd rejected battery report for %s (%u)", snapshot->Path, result);
    }
}

static void
__SendAcAdapterReport(
    _In_ uuid_t                              powerHandle,
    _In_ const struct AcpiAcAdapterSnapshot* snapshot)
{
    struct vali_link_message   msg = VALI_MSG_INIT_HANDLE(powerHandle);
    struct sys_ac_adapter_info info;
    struct timespec            deadline;
    uint32_t                   assignedId = 0;
    oserr_t                    result = OS_EOK;
    oserr_t                    waitStatus;
    int                        status;

    sys_ac_adapter_info_init(&info);
    info.id = 0;
    info.name = (char*)snapshot->Path;
    info.state = __ToProtocolAcState(snapshot->State);

    status = sys_power_report_ac_adapter(GetGrachtClient(), &msg.base, &info);
    if (status != 0) {
        WARNING("acpi: sending AC adapter report for %s failed (%i)", snapshot->Path, status);
        return;
    }

    if (DmTimeFromNow((uint64_t)__POWER_REPORT_TIMEOUT_MS * DM_USEC_PER_MSEC, &deadline) != TIME_MONOTONIC) {
        ERROR("acpi: reading monotonic clock for AC adapter report deadline failed");
        RequestAbandon(&msg.base, "powerd report_ac_adapter");
        return;
    }

    waitStatus = RequestWait(&msg.base, "powerd report_ac_adapter", &deadline, __POWER_REPORT_POLL_MS);
    if (waitStatus != OS_EOK) {
        WARNING("acpi: AC adapter report for %s did not complete (%u)", snapshot->Path, waitStatus);
        return;
    }

    status = sys_power_report_ac_adapter_result(GetGrachtClient(), &msg.base, &result, &assignedId);
    if (status != 0) {
        WARNING("acpi: decoding AC adapter report response for %s failed (%i)", snapshot->Path, status);
        return;
    }
    if (result != OS_EOK) {
        WARNING("acpi: powerd rejected AC adapter report for %s (%u)", snapshot->Path, result);
    }
}

static void
__PowerReportJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    struct AcpiBatterySnapshot   batteryCopy;
    struct AcpiAcAdapterSnapshot acCopy;
    uuid_t                       powerHandle;
    int                          hasBattery;
    int                          hasAc;
    int                          lockResult;

    _CRT_UNUSED(argument);
    _CRT_UNUSED(cancellationToken);

    powerHandle = __WaitForPowerService();
    if (powerHandle == UUID_INVALID) {
        lockResult = mtx_lock(&g_powerLock);
        if (lockResult == thrd_success) {
            g_jobState = __PowerIpcIdle;
            lockResult = mtx_unlock(&g_powerLock);
            if (lockResult != thrd_success) {
                ERROR("acpi: releasing power IPC lock failed (%i)", lockResult);
            }
        } else {
            ERROR("acpi: taking power IPC lock failed (%i)", lockResult);
        }
        return;
    }

    for (;;) {
        hasBattery = 0;
        hasAc = 0;

        lockResult = mtx_lock(&g_powerLock);
        if (lockResult != thrd_success) {
            ERROR("acpi: taking power IPC lock failed (%i)", lockResult);
            return;
        }

        for (uint32_t i = 0; i < ACPI_POWER_MAX_BATTERIES; i++) {
            if (g_batterySlots[i].State == __PowerSlotDirty) {
                batteryCopy = g_batterySlots[i].Snapshot;
                g_batterySlots[i].State = __PowerSlotClean;
                hasBattery = 1;
                break;
            }
        }
        if (!hasBattery) {
            for (uint32_t i = 0; i < ACPI_POWER_MAX_AC_ADAPTERS; i++) {
                if (g_acSlots[i].State == __PowerSlotDirty) {
                    acCopy = g_acSlots[i].Snapshot;
                    g_acSlots[i].State = __PowerSlotClean;
                    hasAc = 1;
                    break;
                }
            }
        }

        if (!hasBattery && !hasAc) {
            g_jobState = __PowerIpcIdle;
        }

        lockResult = mtx_unlock(&g_powerLock);
        if (lockResult != thrd_success) {
            ERROR("acpi: releasing power IPC lock failed (%i)", lockResult);
        }

        if (hasBattery) {
            __SendBatteryReport(powerHandle, &batteryCopy);
            continue;
        }
        if (hasAc) {
            __SendAcAdapterReport(powerHandle, &acCopy);
            continue;
        }
        return;
    }
}

static void
__ScheduleReportJobLocked(void)
{
    uuid_t jobId;

    if (g_jobState == __PowerIpcScheduled) {
        return;
    }
    g_jobState = __PowerIpcScheduled;
    jobId = usched_job_queue(__PowerReportJob, NULL);
    if (jobId == UUID_INVALID) {
        g_jobState = __PowerIpcIdle;
        ERROR("acpi: failed to queue powerd report job");
    }
}

void
AcpiPowerReportBattery(
    _In_ const struct AcpiBatterySnapshot* snapshot)
{
    struct __BatterySlot* target = NULL;
    struct __BatterySlot* freeSlot = NULL;
    int                   lockResult;

    if (snapshot == NULL || !__EnsureInitialized()) {
        return;
    }

    lockResult = mtx_lock(&g_powerLock);
    if (lockResult != thrd_success) {
        ERROR("acpi: taking power IPC lock for battery report failed (%i)", lockResult);
        return;
    }

    for (uint32_t i = 0; i < ACPI_POWER_MAX_BATTERIES; i++) {
        if (g_batterySlots[i].State != __PowerSlotEmpty) {
            if (!strcmp(g_batterySlots[i].Snapshot.Path, snapshot->Path)) {
                target = &g_batterySlots[i];
                break;
            }
        } else if (freeSlot == NULL) {
            freeSlot = &g_batterySlots[i];
        }
    }

    if (target == NULL) {
        target = freeSlot;
    }
    if (target == NULL) {
        WARNING("acpi: battery IPC queue is full, dropping %s", snapshot->Path);
    } else {
        target->Snapshot = *snapshot;
        target->State = __PowerSlotDirty;
        __ScheduleReportJobLocked();
    }

    lockResult = mtx_unlock(&g_powerLock);
    if (lockResult != thrd_success) {
        ERROR("acpi: releasing power IPC lock for battery report failed (%i)", lockResult);
    }
}

void
AcpiPowerReportAcAdapter(
    _In_ const struct AcpiAcAdapterSnapshot* snapshot)
{
    struct __AcAdapterSlot* target = NULL;
    struct __AcAdapterSlot* freeSlot = NULL;
    int                     lockResult;

    if (snapshot == NULL || !__EnsureInitialized()) {
        return;
    }

    lockResult = mtx_lock(&g_powerLock);
    if (lockResult != thrd_success) {
        ERROR("acpi: taking power IPC lock for AC adapter report failed (%i)", lockResult);
        return;
    }

    for (uint32_t i = 0; i < ACPI_POWER_MAX_AC_ADAPTERS; i++) {
        if (g_acSlots[i].State != __PowerSlotEmpty) {
            if (!strcmp(g_acSlots[i].Snapshot.Path, snapshot->Path)) {
                target = &g_acSlots[i];
                break;
            }
        } else if (freeSlot == NULL) {
            freeSlot = &g_acSlots[i];
        }
    }

    if (target == NULL) {
        target = freeSlot;
    }
    if (target == NULL) {
        WARNING("acpi: AC adapter IPC queue is full, dropping %s", snapshot->Path);
    } else {
        target->Snapshot = *snapshot;
        target->State = __PowerSlotDirty;
        __ScheduleReportJobLocked();
    }

    lockResult = mtx_unlock(&g_powerLock);
    if (lockResult != thrd_success) {
        ERROR("acpi: releasing power IPC lock for AC adapter report failed (%i)", lockResult);
    }
}
