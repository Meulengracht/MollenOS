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
 * Broadcom SoC module: the module entry points, the driver contract
 * handlers that deviced calls, and the GPIO controller requests. The module
 * is the driver for the register blocks of the BCM2711 and BCM2712 (the SoC
 * of the Raspberry Pi 4 and 5). Today it serves only the GPIO blocks of the
 * BCM2712 ("brcm,brcmstb-gpio"). Device setup and teardown are in device.c,
 * the register accesses in gio.c.
 *
 * Every GPIO handler has the same shape: take the service lock and find the
 * block, run the request if the block serves, release the lock, then send
 * the answer. A block that is unknown or does not serve gives OS_ENOENT.
 *
 * deviced waits for each answer with its platform bus lock held, so the GPIO
 * handlers must never call deviced. They reach only the service lock of the
 * shared controller host, the mapped registers (DeviceIoRead and DeviceIoWrite are plain
 * loads and stores), logging, and the gracht answer, which is sent without
 * waiting.
 */

#include <controller-host.h>
#include <ddk/devices/device.h>
#include <ddk/utils.h>
#include <ioset.h>

#include <ctt_driver_service_server.h>
#include <ctt_gpio_service_server.h>

#include "device.h"

oserr_t
OnLoad(void)
{
    GioDeviceInitialize();

    // deviced registers and unregisters devices through the driver
    // protocol. The gpio contract follows once a block is set up.
    return PlatformControllerRegisterDriverProtocol("BRCM-SOC", &ctt_driver_server_protocol);
}

void
OnUnload(void)
{
    GioDeviceReleaseAll();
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
    return GioDeviceUnregister(device->Id);
}

void
ctt_driver_register_device_invocation(
    _In_ struct gracht_message*   message,
    _In_ const struct sys_device* description)
{
    (void)message;

    // Only platform devices with the manifest's compatible match this driver.
    if (description->content_type != SYS_DEVICE_CONTENT_PLATFORM) {
        ERROR("BRCM-SOC: device of content type %u is not a platform device",
              (unsigned int)description->content_type);
        return;
    }
    GioDeviceRegister(description->content.platform.id);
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

// A failed send cannot be answered again. deviced runs into its own deadline
// for the request, so the line here only says why.
static void
__LogUnsentAnswer(
    _In_ uuid_t      deviceId,
    _In_ const char* answer,
    _In_ int         result)
{
    if (result != 0) {
        ERROR("BRCM-SOC %u: sending the %s answer failed: %i", deviceId, answer, result);
    }
}

void
ctt_gpio_set_direction_invocation(
    _In_ struct gracht_message*        message,
    _In_ const uuid_t                  deviceId,
    _In_ const uint32_t                line,
    _In_ const enum ctt_gpio_direction direction,
    _In_ const uint32_t                value)
{
    GioBlock_t* block;
    oserr_t     oserr = OS_ENOENT;
    int         result;

    block = GioDeviceLockServing(deviceId);
    if (block != NULL) {
        // The contract ignores value for an input.
        if (direction == CTT_GPIO_DIRECTION_OUTPUT) {
            oserr = GioSetDirection(block, line, 1, value);
        } else if (direction == CTT_GPIO_DIRECTION_INPUT) {
            oserr = GioSetDirection(block, line, 0, 0);
        } else {
            oserr = OS_EINVALPARAMS;
        }
    }
    GioDeviceUnlock();

    result = ctt_gpio_set_direction_response(message, oserr);
    __LogUnsentAnswer(deviceId, "GPIO direction", result);
}

void
ctt_gpio_set_value_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint32_t         line,
    _In_ const uint32_t         value)
{
    GioBlock_t* block;
    oserr_t     oserr = OS_ENOENT;
    int         result;

    block = GioDeviceLockServing(deviceId);
    if (block != NULL) {
        oserr = GioSetValue(block, line, value);
    }
    GioDeviceUnlock();

    result = ctt_gpio_set_value_response(message, oserr);
    __LogUnsentAnswer(deviceId, "GPIO level", result);
}

void
ctt_gpio_get_value_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint32_t         line)
{
    GioBlock_t* block;
    uint32_t    value = 0;
    oserr_t     oserr = OS_ENOENT;
    int         result;

    block = GioDeviceLockServing(deviceId);
    if (block != NULL) {
        oserr = GioGetValue(block, line, &value);
    }
    GioDeviceUnlock();

    result = ctt_gpio_get_value_response(message, oserr, value);
    __LogUnsentAnswer(deviceId, "GPIO read", result);
}

// The STB GPIO blocks are described by the Device Tree and the driver
// uses no interrupts, so deviced never routes a pin through it. The three
// interrupt calls of the contract answer OS_ENOTSUPPORTED.
void
ctt_gpio_interrupt_route_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint32_t         pin,
    _In_ const uint32_t         flags)
{
    int result;
    (void)pin;
    (void)flags;

    result = ctt_gpio_interrupt_route_response(message, OS_ENOTSUPPORTED, CTT_GPIO_ROUTE_DIRECT, 0);
    __LogUnsentAnswer(deviceId, "GPIO interrupt route", result);
}

void
ctt_gpio_interrupt_connect_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint32_t         pin,
    _In_ const uint32_t         flags,
    _In_ const uint32_t         line)
{
    int result;
    (void)pin;
    (void)flags;
    (void)line;

    result = ctt_gpio_interrupt_connect_response(message, OS_ENOTSUPPORTED);
    __LogUnsentAnswer(deviceId, "GPIO interrupt connect", result);
}

void
ctt_gpio_interrupt_disconnect_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint32_t         pin)
{
    int result;
    (void)pin;

    result = ctt_gpio_interrupt_disconnect_response(message, OS_ENOTSUPPORTED);
    __LogUnsentAnswer(deviceId, "GPIO interrupt disconnect", result);
}
