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
 * The adapter of the GPIO contract (protocols/contracts/gpio.gr).
 *
 * Each handler finds the device and takes its ServeLock, so requests of
 * other devices of the module run at the same time. It takes the device's
 * table (OS_ENOENT for a device that is unknown or does not serve,
 * OS_ENOTSUPPORTED for a type without the table or the function), converts
 * the arguments of the request, calls the chip function with the device's
 * State, gives the device back and only then sends the answer. A failed send is
 * logged. See controller-contracts.h.
 */

#include <ctt_gpio_service_server.h>
#include <os/syslog.h>

#include <ddk/platform/controller-module.h>

// Finds the GPIO table of a serving device and takes the device's
// ServeLock. OS_ENOENT: the driver has no such device or it does not serve,
// and deviceOut is NULL with nothing held. OS_ENOTSUPPORTED: its block type
// serves no GPIO requests, and the device is held. deviceOut goes back
// with PlatformControllerModuleUnlock in every case.
static oserr_t
__Lock(
    _In_  uuid_t                           deviceId,
    _Out_ PlatformControllerDevice_t**     deviceOut,
    _Out_ const PlatformGpioOperations_t** operationsOut)
{
    PlatformControllerDevice_t* device;

    device = PlatformControllerModuleLock(deviceId);
    *deviceOut = device;
    if (device == NULL) {
        return OS_ENOENT;
    }
    if (device->Type->Gpio == NULL) {
        return OS_ENOTSUPPORTED;
    }
    *operationsOut = device->Type->Gpio;
    return OS_EOK;
}

void
ctt_gpio_set_direction_invocation(
    _In_ struct gracht_message*        message,
    _In_ const uuid_t                  deviceId,
    _In_ const uint32_t                line,
    _In_ const enum ctt_gpio_direction direction,
    _In_ const uint32_t                value)
{
    const PlatformGpioOperations_t* operations;
    PlatformControllerDevice_t*     device;
    oserr_t                         oserr;
    int                             result;

    oserr = __Lock(deviceId, &device, &operations);
    if (oserr == OS_EOK) {
        if (operations->SetDirection == NULL) {
            oserr = OS_ENOTSUPPORTED;
        } else if (direction == CTT_GPIO_DIRECTION_OUTPUT) {
            oserr = operations->SetDirection(device->State, line, true, value);
        } else if (direction == CTT_GPIO_DIRECTION_INPUT) {
            // The contract ignores value for an input.
            oserr = operations->SetDirection(device->State, line, false, 0);
        } else {
            oserr = OS_EINVALPARAMS;
        }
    }
    PlatformControllerModuleUnlock(device);

    result = ctt_gpio_set_direction_response(message, oserr);
    PlatformControllerModuleLogUnsentAnswer(deviceId, "GPIO direction", result);
}

void
ctt_gpio_set_value_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint32_t         line,
    _In_ const uint32_t         value)
{
    const PlatformGpioOperations_t* operations;
    PlatformControllerDevice_t*     device;
    oserr_t                         oserr;
    int                             result;

    oserr = __Lock(deviceId, &device, &operations);
    if (oserr == OS_EOK) {
        if (operations->SetValue == NULL) {
            oserr = OS_ENOTSUPPORTED;
        } else {
            oserr = operations->SetValue(device->State, line, value);
        }
    }
    PlatformControllerModuleUnlock(device);

    result = ctt_gpio_set_value_response(message, oserr);
    PlatformControllerModuleLogUnsentAnswer(deviceId, "GPIO level", result);
}

void
ctt_gpio_get_value_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint32_t         line)
{
    const PlatformGpioOperations_t* operations;
    PlatformControllerDevice_t*     device;
    uint32_t                        value = 0;
    oserr_t                         oserr;
    int                             result;

    oserr = __Lock(deviceId, &device, &operations);
    if (oserr == OS_EOK) {
        if (operations->GetValue == NULL) {
            oserr = OS_ENOTSUPPORTED;
        } else {
            oserr = operations->GetValue(device->State, line, &value);
        }
    }
    PlatformControllerModuleUnlock(device);

    result = ctt_gpio_get_value_response(message, oserr, value);
    PlatformControllerModuleLogUnsentAnswer(deviceId, "GPIO read", result);
}

void
ctt_gpio_interrupt_route_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint32_t         pin,
    _In_ const uint32_t         flags)
{
    const PlatformGpioOperations_t* operations;
    PlatformControllerDevice_t*     device;
    uint32_t                        resource = 0;
    oserr_t                         oserr;
    int                             result;

    // A route is always direct. resource is answered as the chip left it.
    oserr = __Lock(deviceId, &device, &operations);
    if (oserr == OS_EOK) {
        if (operations->InterruptRoute == NULL) {
            oserr = OS_ENOTSUPPORTED;
        } else {
            oserr = operations->InterruptRoute(device->State, pin, flags, &resource);
        }
    }
    PlatformControllerModuleUnlock(device);

    result = ctt_gpio_interrupt_route_response(message, oserr, CTT_GPIO_ROUTE_DIRECT, resource);
    PlatformControllerModuleLogUnsentAnswer(deviceId, "GPIO interrupt route", result);
}

void
ctt_gpio_interrupt_connect_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint32_t         pin,
    _In_ const uint32_t         flags,
    _In_ const uint32_t         line)
{
    const PlatformGpioOperations_t* operations;
    PlatformControllerDevice_t*     device;
    oserr_t                         oserr;
    int                             result;

    oserr = __Lock(deviceId, &device, &operations);
    if (oserr == OS_EOK) {
        if (operations->InterruptConnect == NULL) {
            oserr = OS_ENOTSUPPORTED;
        } else {
            oserr = operations->InterruptConnect(device->State, pin, flags, line);
        }
    }
    PlatformControllerModuleUnlock(device);

    result = ctt_gpio_interrupt_connect_response(message, oserr);
    PlatformControllerModuleLogUnsentAnswer(deviceId, "GPIO interrupt connect", result);
}

void
ctt_gpio_interrupt_disconnect_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint32_t         pin)
{
    const PlatformGpioOperations_t* operations;
    PlatformControllerDevice_t*     device;
    oserr_t                         oserr;
    int                             result;

    oserr = __Lock(deviceId, &device, &operations);
    if (oserr == OS_EOK) {
        if (operations->InterruptDisconnect == NULL) {
            oserr = OS_ENOTSUPPORTED;
        } else {
            oserr = operations->InterruptDisconnect(device->State, pin);
        }
    }
    PlatformControllerModuleUnlock(device);

    result = ctt_gpio_interrupt_disconnect_response(message, oserr);
    PlatformControllerModuleLogUnsentAnswer(deviceId, "GPIO interrupt disconnect", result);
}
