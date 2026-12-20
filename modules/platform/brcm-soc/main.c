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
 * Broadcom SoC module: the module entry points and the driver contract
 * handlers that deviced calls. The module is the driver for the register
 * blocks of the BCM2711 and BCM2712 (the SoC of the Raspberry Pi 4 and 5):
 * the GPIO blocks of the BCM2712 ("brcm,brcmstb-gpio"), the HDMI dvp blocks
 * ("brcm,brcm2711-dvp") and the power management blocks ("brcm,bcm2711-pm",
 * "brcm,bcm2712-pm"). Device setup and teardown are in device.c, the GPIO,
 * reset, clock and power domain requests in service.c, and the register
 * accesses in gio.c, dvp.c and pm.c.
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
    BrcmSocDeviceInitialize();

    // deviced registers and unregisters devices through the driver
    // protocol. The contracts of a block follow once a block is set up.
    return PlatformControllerRegisterDriverProtocol("BRCM-SOC", &ctt_driver_server_protocol);
}

void
OnUnload(void)
{
    BrcmSocDeviceReleaseAll();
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
    return BrcmSocDeviceUnregister(device->Id);
}

void
ctt_driver_register_device_invocation(
    _In_ struct gracht_message*   message,
    _In_ const struct sys_device* description)
{
    (void)message;

    // Only platform devices with one of the manifest's compatibles match
    // this driver.
    if (description->content_type != SYS_DEVICE_CONTENT_PLATFORM) {
        ERROR("BRCM-SOC: device of content type %u is not a platform device",
              (unsigned int)description->content_type);
        return;
    }
    BrcmSocDeviceRegister(description->content.platform.id);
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
        ERROR("BRCM-SOC: sending the ioctl answer failed: %i", result);
    }
}
