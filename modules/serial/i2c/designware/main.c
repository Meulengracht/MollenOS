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
 * DesignWare I2C module: the module entry points and the driver contract
 * handlers that deviced calls. Controllers are in controller.c. The shared I2C
 * library (modules/serial/i2c/common) serves the I2C contract.
 */

#include <ddk/convert/device.h>
#include <ddk/devices/bus.h>
#include <ddk/devices/device.h>
#include <os/syslog.h>
#include <ioset.h>

#include <ctt_driver_service_server.h>
#include <ctt_i2c_service.h>
#include <sys_device_service_client.h>

#include "designware-i2c.h"

extern gracht_server_t* __crt_get_module_server(void);

oserr_t
OnLoad(void)
{
    int result;

    DesignwareControllersInitialize();

    // deviced registers and unregisters controllers through the driver
    // protocol. Clients call the I2C protocol once deviced names the driver.
    result = gracht_server_register_protocol(
        __crt_get_module_server(),
        &ctt_driver_server_protocol
    );
    if (result) {
        ERROR("designware-i2c: registering the driver protocol failed: %i", result);
        return OS_EUNKNOWN;
    }
    return I2CServiceRegister("designware-i2c");
}

void
OnUnload(void)
{
    // Each controller gets one teardown attempt. A controller whose teardown
    // fails is logged with what it still holds.
    DesignwareControllersReleaseAll();
}

oserr_t
OnEvent(
    _In_ struct ioset_event* event)
{
    if (event == NULL || !(event->events & IOSETSYN)) {
        return OS_ENOENT;
    }

    // Every event other than a controller interrupt belongs to the gracht
    // server. An interrupt descriptor must never reach gracht, which would
    // treat it as an IPC link.
    return DesignwareControllersHandleEvent(event->data.iod);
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
    BusDevice_t* device;

    (void)message;

    // Only PCI functions can be this controller.
    if (description->content_type != SYS_DEVICE_CONTENT_BUS) {
        ERROR("designware-i2c: device of content type %u is not a PCI function",
              (unsigned int)description->content_type);
        return;
    }

    device = (BusDevice_t*)from_sys_device(description);
    if (device == NULL) {
        ERROR("designware-i2c: decoding the device description failed");
        return;
    }
    if (device->Type != BusTypePci) {
        ERROR("designware-i2c %u: the device is not a PCI function (bus type %u)", device->Base.Id, device->Type);
        DesignwareFreeDevice(device);
        return;
    }
    DesignwareControllerRegister(device);
}

void
ctt_driver_get_device_protocols_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId)
{
    int result;

    if (!DesignwareControllerWaitReady(deviceId)) {
        return;
    }

    result = ctt_driver_event_device_protocol_single(
        __crt_get_module_server(),
        message->client,
        deviceId,
        "i2c",
        SERVICE_CTT_I2C_ID
    );
    if (result) {
        ERROR("designware-i2c %u: sending the protocol event failed: %i", deviceId, result);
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
        ERROR("designware-i2c %u: sending the ioctl answer failed: %i", deviceId, result);
    }
}
