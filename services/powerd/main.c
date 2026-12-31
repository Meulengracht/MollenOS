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
 * Power Service
 * - Runs the system shutdown and reboot (sys_power shutdown). It is the only
 *   program with the POWER_CONTROL capability. Other programs ask it, for
 *   example the shutdown tool (apps/shutdown.c).
 * - Meant to grow into the power management of the system, see
 *   docs/system-shutdown-design.md.
 */

#include <ddk/service/caller.h>
#include <ddk/service/service.h>
#include <os/syslog.h>
#include <os/types/capabilities.h>
#include <gracht/server.h>
#include <internal/_utils.h>

#include "shutdown.h"
#include "supply.h"

#include <sys_power_service_server.h>

static gracht_server_t* g_powerServer = NULL;

void
ServiceInitialize(
    _In_ struct ServiceStartupOptions* startupOptions)
{
    int result;

    g_powerServer = startupOptions->Server;
    PowerShutdownInitialize();
    PowerSupplyInitialize();
    result = gracht_server_register_protocol(startupOptions->Server, &sys_power_server_protocol);
    if (result != 0) {
        ERROR("powerd: failed to register the power protocol: %i", result);
    }
}

void
sys_power_shutdown_invocation(
    _In_ struct gracht_message*       message,
    _In_ const enum sys_shutdown_kind kind)
{
    uint64_t principal = 0;
    oserr_t  oserr;
    int      status;

    // TODO: powerd does not check its callers yet, so any program may shut
    // the system down. Capability checks are needed here. In the end they
    // should rest on file or user capabilities, which the OS does not have
    // yet (docs/system-shutdown-design.md, Decisions, item 4).
    if (message->security.source == GRACHT_SECURITY_KERNEL) {
        principal = message->security.principal;
    }

    // A shutdown that works does not return, so only a refusal is answered.
    oserr = PowerShutdown((unsigned int)kind, principal);
    status = sys_power_shutdown_response(message, oserr);
    if (status != 0) {
        ERROR("powerd: the answer to the shutdown request could not be sent: %i", status);
    }
}

void
sys_power_get_battery_invocation(
    _In_ struct gracht_message* message,
    _In_ const uint32_t         after)
{
    struct sys_battery_info info;
    PowerBatteryStorage_t   storage;
    oserr_t                 oserr;
    int                     status;

    sys_battery_info_init(&info);
    oserr = PowerSupplyGetBattery(after, &info, &storage);
    status = sys_power_get_battery_response(message, oserr, &info);
    if (status != 0) {
        ERROR("powerd: the answer to get_battery could not be sent: %i", status);
    }
}

void
sys_power_get_ac_adapter_invocation(
    _In_ struct gracht_message* message,
    _In_ const uint32_t         after)
{
    struct sys_ac_adapter_info info;
    PowerAcAdapterStorage_t    storage;
    oserr_t                    oserr;
    int                        status;

    sys_ac_adapter_info_init(&info);
    oserr = PowerSupplyGetAcAdapter(after, &info, &storage);
    status = sys_power_get_ac_adapter_response(message, oserr, &info);
    if (status != 0) {
        ERROR("powerd: the answer to get_ac_adapter could not be sent: %i", status);
    }
}

void
sys_power_report_battery_invocation(
    _In_ struct gracht_message*       message,
    _In_ const struct sys_battery_info* info)
{
    struct sys_battery_info snapshot;
    PowerBatteryStorage_t   storage;
    uint32_t                id = 0;
    oserr_t                 oserr;
    int                     status;

    if (!ServiceCallerHasCapabilities(&message->security, CAPABILITY_FIRMWARE_ACCESS)) {
        WARNING("powerd: refused report_battery from caller without FIRMWARE_ACCESS");
        status = sys_power_report_battery_response(message, OS_EPERMISSIONS, 0);
        if (status != 0) {
            ERROR("powerd: the refusal to report_battery could not be sent: %i", status);
        }
        return;
    }

    oserr = PowerSupplyReportBattery(info, &id, &snapshot, &storage);
    status = sys_power_report_battery_response(message, oserr, id);
    if (status != 0) {
        ERROR("powerd: the answer to report_battery could not be sent: %i", status);
    }

    if (oserr == OS_EOK && g_powerServer != NULL) {
        status = sys_power_event_battery_changed_all(g_powerServer, &snapshot);
        if (status != 0) {
            WARNING("powerd: broadcasting battery_changed failed: %i", status);
        }
    }
}

void
sys_power_report_ac_adapter_invocation(
    _In_ struct gracht_message*          message,
    _In_ const struct sys_ac_adapter_info* info)
{
    struct sys_ac_adapter_info snapshot;
    PowerAcAdapterStorage_t    storage;
    uint32_t                   id = 0;
    oserr_t                    oserr;
    int                        status;

    if (!ServiceCallerHasCapabilities(&message->security, CAPABILITY_FIRMWARE_ACCESS)) {
        WARNING("powerd: refused report_ac_adapter from caller without FIRMWARE_ACCESS");
        status = sys_power_report_ac_adapter_response(message, OS_EPERMISSIONS, 0);
        if (status != 0) {
            ERROR("powerd: the refusal to report_ac_adapter could not be sent: %i", status);
        }
        return;
    }

    oserr = PowerSupplyReportAcAdapter(info, &id, &snapshot, &storage);
    status = sys_power_report_ac_adapter_response(message, oserr, id);
    if (status != 0) {
        ERROR("powerd: the answer to report_ac_adapter could not be sent: %i", status);
    }

    if (oserr == OS_EOK && g_powerServer != NULL) {
        status = sys_power_event_ac_adapter_changed_all(g_powerServer, &snapshot);
        if (status != 0) {
            WARNING("powerd: broadcasting ac_adapter_changed failed: %i", status);
        }
    }
}
