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
 * I2C HID module: the module entry points and the driver contract handlers
 * that deviced calls. Devices are in device.c.
 */

#include <ddk/devices/device.h>
#include <ddk/utils.h>
#include <ioset.h>

#include <ctt_driver_service_server.h>
#include <ctt_input_service_server.h>

#include "i2c-hid.h"

extern gracht_server_t* __crt_get_module_server(void);

oserr_t
OnLoad(void)
{
    int result;

    I2CHidDevicesInitialize();

    // deviced registers and unregisters devices through the driver
    // protocol. Input clients subscribe through the input protocol.
    result = gracht_server_register_protocol(__crt_get_module_server(), &ctt_driver_server_protocol);
    if (result) {
        ERROR("i2c-hid: registering the driver protocol failed: %i", result);
        return OS_EUNKNOWN;
    }

    result = gracht_server_register_protocol(__crt_get_module_server(), &ctt_input_server_protocol);
    if (result) {
        ERROR("i2c-hid: registering the input protocol failed: %i", result);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

void
OnUnload(void)
{
    I2CHidDevicesReleaseAll();
}

oserr_t
OnEvent(
    _In_ struct ioset_event* event)
{
    if (event == NULL || !(event->events & IOSETSYN)) {
        return OS_ENOENT;
    }

    // Every event other than a device's interrupt belongs to the gracht
    // server. An interrupt descriptor must never reach gracht, which would
    // treat it as an IPC link.
    return I2CHidDevicesHandleEvent(event->data.iod);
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

    // Only the ACPI device bus publishes HID over I2C devices (I4).
    if (description->content_type != SYS_DEVICE_CONTENT_ACPI) {
        ERROR("i2c-hid: device of content type %u is not an ACPI device",
              (unsigned int)description->content_type);
        return;
    }

    // The start runs here, in the job of this request. It waits for
    // transfers, whose answers the module's event loop takes.
    path = description->content.acpi.path != NULL ? description->content.acpi.path : "-";
    I2CHidDeviceRegister(description->content.acpi.id, path);
}

void
ctt_driver_get_device_protocols_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId)
{
    int result;

    if (!I2CHidDeviceServes(deviceId)) {
        return;
    }

    result = ctt_driver_event_device_protocol_single(
        __crt_get_module_server(),
        message->client,
        deviceId,
        "input",
        SERVICE_CTT_INPUT_ID
    );
    if (result) {
        ERROR("HID %u: sending the protocol event failed: %i", deviceId, result);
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
        ERROR("HID %u: sending the ioctl answer failed: %i", deviceId, result);
    }
}
