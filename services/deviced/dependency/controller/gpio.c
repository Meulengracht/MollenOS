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
