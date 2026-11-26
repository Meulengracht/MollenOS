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
 * Raspberry Pi firmware module: the module entry points and the driver
 * contract handlers that deviced calls. Device setup and teardown are in
 * device.c, and the GPIO and clock controller requests in service.c.
 */

#include <ddk/devices/device.h>
#include <ddk/utils.h>
#include <ioset.h>

#include <ctt_driver_service_server.h>

#include "device.h"

extern gracht_server_t* __crt_get_module_server(void);

oserr_t
OnLoad(void)
{
    int result;

    RpiDeviceInitialize();

    // deviced registers and unregisters devices through the driver
    // protocol. The gpio and clock contracts follow once a device is set up.
    result = gracht_server_register_protocol(__crt_get_module_server(), &ctt_driver_server_protocol);
    if (result) {
        ERROR("RPI-FW: registering the driver protocol failed: %i", result);
        return OS_EUNKNOWN;
    }

    return RpiDeviceStartCleanupJob();
}

void
OnUnload(void)
{
    oserr_t oserr;

    // The cleanup job must have ended before the devices get their last
    // teardown attempt. RpiDeviceStopCleanupJob logs its own failures.
    oserr = RpiDeviceStopCleanupJob();
    if (oserr != OS_EOK) {
        return;
    }
    RpiDeviceReleaseAll();
}

oserr_t
OnEvent(
    _In_ struct ioset_event* event)
{
    // The driver has no interrupt or other events of its own. Everything
    // belongs to the IPC server.
    (void)event;
    return OS_ENOENT;
}

oserr_t
OnUnregister(
    _In_ Device_t* device)
{
    return RpiDeviceUnregister(device->Id);
}

void
ctt_driver_register_device_invocation(
    _In_ struct gracht_message*   message,
    _In_ const struct sys_device* description)
{
    (void)message;

    // Only the platform device of the mailbox matches this driver.
    if (description->content_type != SYS_DEVICE_CONTENT_PLATFORM) {
        ERROR("RPI-FW: device of content type %u is not a platform device", (unsigned int)description->content_type);
        return;
    }
    RpiDeviceRegister(description->content.platform.id);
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
        ERROR("RPI-FW: sending the ioctl answer failed: %i", result);
    }
}

// The DDK's device client calls these for deviced events. The driver does
// not subscribe to any, so both are empty, as in the SDHCI module.
void sys_device_event_protocol_device_invocation(void) { }
void sys_device_event_device_update_invocation(void) { }
