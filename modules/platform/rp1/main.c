/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * RP1 module: the module entry points and the driver contract handlers that
 * deviced calls. Device setup and teardown are in device.c, and the clock
 * requests in service.c.
 */

#include <controller-host.h>
#include <ddk/devices/device.h>
#include <ddk/utils.h>
#include <ioset.h>

#include <ctt_driver_service_server.h>

#include "device.h"

oserr_t
OnLoad(void)
{
    Rp1DeviceInitialize();

    // deviced registers and unregisters devices through the driver
    // protocol. The contract of a block follows once a block is set up.
    return PlatformControllerRegisterDriverProtocol("RP1", &ctt_driver_server_protocol);
}

void
OnUnload(void)
{
    Rp1DeviceReleaseAll();
}

oserr_t
OnEvent(
    _In_ struct ioset_event* event)
{
    // The driver uses no interrupts. Everything belongs to the IPC server.
    (void)event;
    return OS_ENOENT;
}

oserr_t
OnUnregister(
    _In_ Device_t* device)
{
    return Rp1DeviceUnregister(device->Id);
}

void
ctt_driver_register_device_invocation(
    _In_ struct gracht_message*   message,
    _In_ const struct sys_device* description)
{
    (void)message;

    // deviced describes every RP1 block as a platform device.
    if (description->content_type != SYS_DEVICE_CONTENT_PLATFORM) {
        ERROR("RP1: device of content type %u is not a platform device",
              (unsigned int)description->content_type);
        return;
    }
    Rp1DeviceRegister(description->content.platform.id);
}

void
ctt_driver_get_device_protocols_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId)
{
    // deviced learns that the device is a controller from
    // DeviceControllerEnable, so nothing is published here.
    (void)message;
    (void)deviceId;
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
    (void)deviceId;
    (void)request;
    (void)data;
    (void)count;

    result = ctt_driver_ioctl_response(message, NULL, 0, OS_ENOTSUPPORTED);
    if (result) {
        ERROR("RP1: sending the ioctl answer failed: %i", result);
    }
}
