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

#include <ddk/service.h>
#include <ddk/utils.h>
#include <gracht/server.h>
#include <internal/_utils.h>

#include "shutdown.h"

#include <sys_power_service_server.h>

void
ServiceInitialize(
    _In_ struct ServiceStartupOptions* startupOptions)
{
    int result;

    PowerShutdownInitialize();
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

// The file and device service clients in libddk handle these events, so they
// must exist. powerd does not subscribe to them, and they never arrive.
void
sys_file_event_storage_ready_invocation(
    _In_ gracht_client_t* client,
    _In_ const char*      path)
{
    _CRT_UNUSED(client);
    _CRT_UNUSED(path);
}

void
sys_device_event_protocol_device_invocation(
    _In_ gracht_client_t* client,
    _In_ const uuid_t     deviceId,
    _In_ const uuid_t     driverId,
    _In_ const uint8_t    protocolId)
{
    _CRT_UNUSED(client);
    _CRT_UNUSED(deviceId);
    _CRT_UNUSED(driverId);
    _CRT_UNUSED(protocolId);
}

void
sys_device_event_device_update_invocation(
    _In_ gracht_client_t* client,
    _In_ const uuid_t     deviceId,
    _In_ const uint8_t    connected)
{
    _CRT_UNUSED(client);
    _CRT_UNUSED(deviceId);
    _CRT_UNUSED(connected);
}
