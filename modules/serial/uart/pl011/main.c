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
    // A port whose teardown fails keeps its interrupt and shared memory, so
    // the kernel never calls a handler whose memory is gone. It is logged.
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
OnUnregister(
    _In_ Device_t* device)
{
    return Pl011PortUnregister(device->Id);
}

void
ctt_driver_register_device_invocation(
    _In_ struct gracht_message*   message,
    _In_ const struct sys_device* description)
{
    (void)message;

    // deviced publishes every RP1 block, and the SoC's ports, as platform
    // devices. Other descriptions are not ours.
    if (description->content_type != SYS_DEVICE_CONTENT_PLATFORM) {
        ERROR("PL011: device of content type %u is not a platform device", (unsigned int)description->content_type);
        return;
    }
    Pl011PortRegister(description->content.platform.id);
}

void
ctt_driver_get_device_protocols_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId)
{
    Pl011Port_t* port;
    int          result = 0;

    // The driver contract carries the protocol ID in 8 bits, so only the
    // low byte of the generated ID is sent.
    port = Pl011PortLock(deviceId);
    if (port != NULL) {
        result = ctt_driver_event_device_protocol_single(
            __crt_get_module_server(),
            message->client,
            deviceId,
            "serial",
            (uint8_t)(SERVICE_CTT_SERIAL_ID & 0xFF)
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

// Events of the device service client. The generated client code calls these
// handlers, so they must exist. This driver has no use for the events.
void
sys_device_event_protocol_device_invocation(
    _In_ gracht_client_t* client,
    _In_ uuid_t           deviceId,
    _In_ uuid_t           driverId,
    _In_ uint8_t          protocolId)
{
    (void)client;
    (void)deviceId;
    (void)driverId;
    (void)protocolId;
}

void
sys_device_event_device_update_invocation(
    _In_ gracht_client_t* client,
    _In_ uuid_t           deviceId,
    _In_ uint8_t          connected)
{
    (void)client;
    (void)deviceId;
    (void)connected;
}
