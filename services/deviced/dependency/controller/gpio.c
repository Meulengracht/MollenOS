/**
 * Copyright, Philip Meulengracht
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
 * GPIO lines inside deviced, see gpio.h. A request goes to the driver of the
 * device that enabled DEVICE_CONTROLLER_GPIO for the line's controller node.
 */

#include <ddk/devices/controller.h>
#include <ddk/utils.h>

#include <dependency/controller/calls.h>
#include <dependency/controller/record.h>
#include <dependency/controller/gpio.h>

struct DmController*
DmGpioFindController(
    _In_ uint32_t gpioNode)
{
    struct DmController* controller;

    for (controller = DmControllerNext(NULL); controller != NULL; controller = DmControllerNext(controller)) {
        if ((controller->Kinds & DEVICE_CONTROLLER_GPIO) && controller->GpioNode == gpioNode) {
            return controller;
        }
    }
    return NULL;
}

// Finds the GPIO controller of a node. A request to it then goes through
// calls.h, which refuses an ended controller.
static oserr_t
__GpioController(
    _In_  uint32_t              gpioNode,
    _Out_ struct DmController** controllerOut)
{
    struct DmController* controller = DmGpioFindController(gpioNode);

    if (controller == NULL) {
        return OS_ENOENT;
    }
    *controllerOut = controller;
    return OS_EOK;
}

oserr_t
DmGpioSetDirection(
    _In_ uint32_t controller,
    _In_ uint32_t line,
    _In_ uint32_t direction,
    _In_ uint32_t value)
{
    struct DmController* gpio;
    oserr_t              status;

    if ((direction != DM_GPIO_INPUT && direction != DM_GPIO_OUTPUT) || value > 1 ||
        (direction == DM_GPIO_INPUT && value != 0)) {
        return OS_EINVALPARAMS;
    }

    status = __GpioController(controller, &gpio);
    if (status != OS_EOK) {
        return status;
    }
    return DmControllerGpioSetDirection(gpio, line, direction, value);
}

oserr_t
DmGpioSetValue(
    _In_ uint32_t controller,
    _In_ uint32_t line,
    _In_ uint32_t value)
{
    struct DmController* gpio;
    oserr_t              status;

    if (value > 1) {
        return OS_EINVALPARAMS;
    }

    status = __GpioController(controller, &gpio);
    if (status != OS_EOK) {
        return status;
    }
    return DmControllerGpioSetValue(gpio, line, value);
}

oserr_t
DmGpioGetValue(
    _In_  uint32_t  controller,
    _In_  uint32_t  line,
    _Out_ uint32_t* value)
{
    struct DmController* gpio;
    uint32_t             level;
    oserr_t              status;

    status = __GpioController(controller, &gpio);
    if (status != OS_EOK) {
        return status;
    }

    status = DmControllerGpioGetValue(gpio, line, &level);
    if (status != OS_EOK) {
        return status;
    }

    // A driver must answer with a wire level. Anything else is a protocol error.
    if (level > 1) {
        ERROR("DmGpioGetValue: GPIO node %u line %u answered level %u", controller, line, level);
        return OS_EPROTOCOL;
    }
    *value = level;
    return OS_EOK;
}

int
DmGpioIsReady(
    _In_ uint32_t controller)
{
    struct DmController* gpio = DmGpioFindController(controller);

    return gpio != NULL && gpio->State == DmControllerWorking;
}

oserr_t
DmGpioAddUser(
    _In_ uint32_t controller)
{
    struct DmController* gpio;
    oserr_t              status;

    status = __GpioController(controller, &gpio);
    if (status != OS_EOK) {
        return status;
    }

    // An ended controller takes no new users.
    if (gpio->State == DmControllerEnded) {
        return OS_ENOTCONNECTED;
    }

    if (gpio->GpioUsers == UINT32_MAX) {
        ERROR("DmGpioAddUser: GPIO controller node %u has too many users", controller);
        return OS_EOVERFLOW;
    }
    gpio->GpioUsers++;
    return OS_EOK;
}

void
DmGpioRemoveUser(
    _In_ uint32_t controller)
{
    struct DmController* gpio = DmGpioFindController(controller);

    if (gpio == NULL || gpio->GpioUsers == 0) {
        ERROR("DmGpioRemoveUser: GPIO node %u has no user to remove", controller);
        return;
    }
    gpio->GpioUsers--;
}

/******************************************************************************
 * Interrupt routes of the ACPI device bus.
 *****************************************************************************/

// The route kind of a pin with a line of its own (gpio_route DIRECT in
// contracts/gpio.gr).
#define __ROUTE_DIRECT 1U

oserr_t
DmGpioInterruptRouteAcpi(
    _In_  const char* controller,
    _In_  uint32_t    pin,
    _In_  uint32_t    flags,
    _Out_ uint32_t*   resourceIndex)
{
    struct DmController* gpio = DmControllerFindAcpi(controller, DEVICE_CONTROLLER_GPIO);
    uint32_t             kind;
    uint32_t             index;
    oserr_t              status;

    if (gpio == NULL) {
        return OS_ENOENT;
    }

    status = DmControllerGpioInterruptRoute(gpio, pin, flags, &kind, &index);
    if (status != OS_EOK) {
        return status;
    }

    if (kind != __ROUTE_DIRECT) {
        WARNING("DmGpioInterruptRouteAcpi: %s answered the route kind %u for pin %u, which deviced does not know",
                controller, kind, pin);
        return OS_ENOTSUPPORTED;
    }
    *resourceIndex = index;
    return OS_EOK;
}

oserr_t
DmGpioInterruptConnectAcpi(
    _In_ const char* controller,
    _In_ uint32_t    pin,
    _In_ uint32_t    flags,
    _In_ uint32_t    line)
{
    struct DmController* gpio = DmControllerFindAcpi(controller, DEVICE_CONTROLLER_GPIO);
    oserr_t              status;

    if (gpio == NULL) {
        return OS_ENOENT;
    }

    if (gpio->GpioUsers == UINT32_MAX) {
        ERROR("DmGpioInterruptConnectAcpi: GPIO controller %s has too many users", controller);
        return OS_EOVERFLOW;
    }

    status = DmControllerGpioInterruptConnect(gpio, pin, flags, line);
    if (status != OS_EOK) {
        return status;
    }
    gpio->GpioUsers++;
    return OS_EOK;
}

oserr_t
DmGpioInterruptDisconnectAcpi(
    _In_ const char* controller,
    _In_ uint32_t    pin)
{
    struct DmController* gpio = DmControllerFindAcpi(controller, DEVICE_CONTROLLER_GPIO);
    oserr_t              status;

    if (gpio == NULL || gpio->GpioUsers == 0) {
        ERROR("DmGpioInterruptDisconnectAcpi: GPIO controller %s has no connected pin %u", controller, pin);
        return OS_ENOENT;
    }

    // OS_ENOENT from the driver: the pin is not connected there (gpio.gr).
    // That is the answer to a retry after a disconnect whose answer was lost,
    // so the pin stops counting as a user like after OS_EOK.
    status = DmControllerGpioInterruptDisconnect(gpio, pin);
    if (status == OS_ENOENT) {
        status = OS_ENOTCONNECTED;
    }
    if (status != OS_EOK && status != OS_ENOTCONNECTED) {
        return status;
    }
    gpio->GpioUsers--;
    return status;
}
