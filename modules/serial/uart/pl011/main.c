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
 * PL011 serial port module: the module entry points and the driver contract
 * handlers that deviced calls. Port setup and teardown are in port.c, and
 * the serial contract in service.c.
 */

#include <ddk/devices/device.h>
#include <ddk/utils.h>
#include <ioset.h>

#include <ctt_driver_service_server.h>
#include <ctt_serial_service.h>
#include <sys_device_service_client.h>

#include "pl011.h"

extern gracht_server_t* __crt_get_module_server(void);

oserr_t
OnLoad(void)
{
    int result;

    Pl011PortsInitialize();

    // deviced registers and unregisters ports through the driver protocol.
    // The serial protocol follows once a port is ready.
    result = gracht_server_register_protocol(
        __crt_get_module_server(),
        &ctt_driver_server_protocol
    );
    if (result) {
        ERROR("PL011: registering the driver protocol failed: %i", result);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

void
OnUnload(void)
{
    // Each port gets one teardown attempt. A port whose teardown fails is
    // logged with what it still holds.
    Pl011PortsReleaseAll();
}

oserr_t
OnEvent(
    _In_ struct ioset_event* event)
{
    if (event == NULL || !(event->events & IOSETSYN)) {
        return OS_ENOENT;
    }

    // Every event other than a port interrupt belongs to the gracht server.
    // An interrupt descriptor must never reach gracht, which would treat it
    // as an IPC link.
    return Pl011PortsHandleEvent(event->data.iod);
}

oserr_t
OnDeviceRemove(
    _In_ uuid_t                  deviceId,
    _In_ enum DeviceRemoveReason reason)
{
    // The devices of this driver are not removed while the system runs.
    (void)deviceId;
    (void)reason;
    return OS_ENOTSUPPORTED;
}

void
ctt_driver_register_device_invocation(
    _In_ struct gracht_message*   message,
    _In_ const struct sys_device* description)
{
    const char* path;

    (void)message;

    // deviced publishes the RP1 blocks and the SoC's ports as platform
    // devices, which have a reference clock.
    if (description->content_type == SYS_DEVICE_CONTENT_PLATFORM) {
        Pl011PortRegister(description->content.platform.id, PL011_RATE_FROM_CLOCK, NULL);
        return;
    }

    // The ACPI device bus publishes an ARMH0011 port, which has no clock
    // (stage B3 of docs/acpi-device-bus-design.md). The console port the
    // kernel uses is kept by the bus and never sent here.
    if (description->content_type == SYS_DEVICE_CONTENT_ACPI) {
        path = description->content.acpi.path != NULL ? description->content.acpi.path : "-";
        Pl011PortRegister(description->content.acpi.id, PL011_RATE_FIXED, path);
        return;
    }

    ERROR("PL011: device of content type %u is neither a platform nor an ACPI device",
        (unsigned int)description->content_type);
}

void
ctt_driver_get_device_protocols_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId)
{
    Pl011Port_t* port;
    int          result = 0;

    port = Pl011PortLock(deviceId);
    if (port != NULL) {
        result = ctt_driver_event_device_protocol_single(
            __crt_get_module_server(),
            message->client,
            deviceId,
            "serial",
            SERVICE_CTT_SERIAL_ID
        );
    }
    Pl011PortUnlock();

    if (result) {
        ERROR("PL011 %u: sending the protocol event failed: %i", deviceId, result);
    }
}

void
ctt_driver_ioctl_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const unsigned int     request,
    _In_ const uint8_t*         data,
    _In_ const uint32_t         count)
{
    int result;
    (void)request;
    (void)data;
    (void)count;

    result = ctt_driver_ioctl_response(message, NULL, 0, OS_ENOTSUPPORTED);
    if (result) {
        ERROR("PL011 %u: sending the ioctl answer failed: %i", deviceId, result);
    }
}
