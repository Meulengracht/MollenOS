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
 *
 * Everything here runs with the platform bus lock held.
 */

#include <ddk/devices/controller.h>
#include <ddk/utils.h>

#include <bus/platform/records.h>
#include <bus/platform/controller/record.h>
#include <bus/platform/controller/gpio.h>

struct PlatformController*
PlatformGpioFindController(
    _In_ struct PlatformBus* bus,
    _In_ uint32_t            gpioNode)
{
    struct PlatformEntry* entry;

    for (entry = bus->Entries; entry != NULL; entry = entry->Next) {
        if (entry->Controller != NULL && (entry->Controller->Kinds & DEVICE_CONTROLLER_GPIO) &&
            entry->Controller->GpioNode == gpioNode) {
            return entry->Controller;
        }
    }
    return NULL;
}

static oserr_t
__GpioController(
    _In_  struct PlatformBus*         bus,
    _In_  uint32_t                    gpioNode,
    _Out_ struct PlatformController** controllerOut)
{
    struct PlatformController* controller = PlatformGpioFindController(bus, gpioNode);

    if (controller == NULL) {
        return OS_ENOENT;
    }
    if (controller->State == PlatformControllerEnded) {
        return OS_ENOTCONNECTED;
    }
    *controllerOut = controller;
    return OS_EOK;
}

oserr_t
PlatformGpioSetDirection(
    _In_ struct PlatformBus* bus,
    _In_ uint32_t            controller,
    _In_ uint32_t            line,
    _In_ uint32_t            direction,
    _In_ uint32_t            value)
{
    struct PlatformController* gpio;
    oserr_t                    status;

    if ((direction != PLATFORM_GPIO_INPUT && direction != PLATFORM_GPIO_OUTPUT) || value > 1 ||
        (direction == PLATFORM_GPIO_INPUT && value != 0)) {
        return OS_EINVALPARAMS;
    }

    status = __GpioController(bus, controller, &gpio);
    if (status != OS_EOK) {
        return status;
    }
    return PlatformControllerCheckResult(
        gpio,
        PlatformControllerGpioSetDirection(&gpio->Target, line, direction, value)
    );
}

oserr_t
PlatformGpioSetValue(
    _In_ struct PlatformBus* bus,
    _In_ uint32_t            controller,
    _In_ uint32_t            line,
    _In_ uint32_t            value)
{
    struct PlatformController* gpio;
    oserr_t                    status;

    if (value > 1) {
        return OS_EINVALPARAMS;
    }

    status = __GpioController(bus, controller, &gpio);
    if (status != OS_EOK) {
        return status;
    }
    return PlatformControllerCheckResult(
        gpio,
        PlatformControllerGpioSetValue(&gpio->Target, line, value)
    );
}

oserr_t
PlatformGpioGetValue(
    _In_  struct PlatformBus* bus,
    _In_  uint32_t            controller,
    _In_  uint32_t            line,
    _Out_ uint32_t*           value)
{
    struct PlatformController* gpio;
    uint32_t                   level;
    oserr_t                    status;

    status = __GpioController(bus, controller, &gpio);
    if (status != OS_EOK) {
        return status;
    }

    status = PlatformControllerCheckResult(
        gpio,
        PlatformControllerGpioGetValue(&gpio->Target, line, &level)
    );
    if (status != OS_EOK) {
        return status;
    }

    // A driver must answer with a wire level. Anything else is a protocol error.
    if (level > 1) {
        ERROR("PlatformGpioGetValue: GPIO node %u line %u answered level %u", controller, line, level);
        return OS_EPROTOCOL;
    }
    *value = level;
    return OS_EOK;
}

int
PlatformGpioIsReady(
    _In_ struct PlatformBus* bus,
    _In_ uint32_t            controller)
{
    struct PlatformController* gpio = PlatformGpioFindController(bus, controller);

    return gpio != NULL && gpio->State == PlatformControllerWorking;
}

oserr_t
PlatformGpioAddUser(
    _In_ struct PlatformBus* bus,
    _In_ uint32_t            controller)
{
    struct PlatformController* gpio;
    oserr_t                    status;

    status = __GpioController(bus, controller, &gpio);
    if (status != OS_EOK) {
        return status;
    }

    if (gpio->GpioUsers == UINT32_MAX) {
        ERROR("PlatformGpioAddUser: GPIO controller node %u has too many users", controller);
        return OS_EOVERFLOW;
    }
    gpio->GpioUsers++;
    return OS_EOK;
}

void
PlatformGpioRemoveUser(
    _In_ struct PlatformBus* bus,
    _In_ uint32_t            controller)
{
    struct PlatformController* gpio = PlatformGpioFindController(bus, controller);

    if (gpio == NULL || gpio->GpioUsers == 0) {
        ERROR("PlatformGpioRemoveUser: GPIO node %u has no user to remove", controller);
        return;
    }
    gpio->GpioUsers--;
}
