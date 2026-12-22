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
#include <dependency/owners.h>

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
// calls.h, which refuses an ended controller. Needs the dependency lock.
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

// Finds the GPIO controller of a node under the dependency lock and gives
// the lock back. The caller is a GPIO user of the controller, so the record
// stays after the lock is given back.
static oserr_t
__GpioControllerOfUser(
    _In_  uint32_t              gpioNode,
    _Out_ struct DmController** controllerOut)
{
    oserr_t status;

    DmDependencyLock();
    status = __GpioController(gpioNode, controllerOut);
    DmDependencyUnlock();
    return status;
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

    status = __GpioControllerOfUser(controller, &gpio);
    if (status != OS_EOK) {
        return status;
    }

    usched_mtx_lock(&gpio->OperationLock);
    status = DmControllerGpioSetDirection(gpio, line, direction, value);
    usched_mtx_unlock(&gpio->OperationLock);
    return status;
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

    status = __GpioControllerOfUser(controller, &gpio);
    if (status != OS_EOK) {
        return status;
    }

    usched_mtx_lock(&gpio->OperationLock);
    status = DmControllerGpioSetValue(gpio, line, value);
    usched_mtx_unlock(&gpio->OperationLock);
    return status;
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

    status = __GpioControllerOfUser(controller, &gpio);
    if (status != OS_EOK) {
        return status;
    }

    usched_mtx_lock(&gpio->OperationLock);
    status = DmControllerGpioGetValue(gpio, line, &level);
    usched_mtx_unlock(&gpio->OperationLock);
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
 * The GPIO line owner: the GPIO line entries (FdtPlatformGpio) of the
 * dependency plans that name lines of the controller.
 *****************************************************************************/

// The owner's Accepts. DmDependencyFindOwner calls it with the dependency
// lock held, which protects State. An ended controller accepts nothing, so
// a device that names its lines waits again.
static int
__GpioLinesAccepts(
    _In_ void*                               context,
    _In_ const struct FdtPlatformDependency* dependency)
{
    struct DmController* controller = context;

    return controller->State == DmControllerWorking && dependency->Kind == FdtPlatformGpio;
}

// Makes the device a GPIO user of the controller, which keeps the record
// while the device is prepared and lets its driver's line requests reach the
// controller. Changes no hardware. The token is the record.
static oserr_t
__GpioLinesAcquire(
    _In_  void*                               context,
    _In_  const struct FdtPlatformDependency* dependency,
    _Out_ void**                              token)
{
    struct DmController* controller = context;
    oserr_t              status = OS_EOK;

    _CRT_UNUSED(dependency);

    DmDependencyLock();
    if (controller->State != DmControllerWorking) {
        status = OS_ENOTCONNECTED;
    } else if (controller->GpioUsers == UINT32_MAX) {
        ERROR("__GpioLinesAcquire: GPIO controller node %u has too many users (%u)",
              controller->GpioNode, OS_EOVERFLOW);
        status = OS_EOVERFLOW;
    } else {
        controller->GpioUsers++;
    }
    DmDependencyUnlock();

    if (status == OS_EOK) {
        *token = controller;
    }
    return status;
}

// Takes the device's GPIO use back. It works for an ended controller as
// well, so a device can always stop. The line keeps the level it has.
static oserr_t
__GpioLinesRelease(
    _In_ void* context,
    _In_ void* token)
{
    struct DmController* controller = context;

    _CRT_UNUSED(token);

    DmDependencyLock();
    if (controller->GpioUsers == 0) {
        ERROR("__GpioLinesRelease: GPIO controller node %u has no user to remove", controller->GpioNode);
    } else {
        controller->GpioUsers--;
    }
    DmDependencyUnlock();
    return OS_EOK;
}

static const struct DmDependencyOperations g_gpioLineOperations = {
    .Acquire = __GpioLinesAcquire,
    .Release = __GpioLinesRelease,
    .Accepts = __GpioLinesAccepts
};

oserr_t
DmGpioLinesRegister(
    _In_ struct DmController* controller,
    _In_ uint32_t             gpioNode)
{
    oserr_t status;

    status = DmDependencyRegister(gpioNode, FdtPlatformGpio, &g_gpioLineOperations, controller);
    if (status != OS_EOK) {
        ERROR("DmGpioLinesRegister: GPIO node %u could not be registered for its lines (%u)", gpioNode, status);
    }
    return status;
}

uint32_t
DmGpioLinesUsers(
    _In_ const struct DmController* controller)
{
    if (controller->GpioNode == FDT_CONTROLLER_NONE) {
        return 0;
    }
    return DmDependencyUsers(controller->GpioNode, FdtPlatformGpio);
}

oserr_t
DmGpioLinesUnregister(
    _In_ struct DmController* controller)
{
    uint32_t users;
    oserr_t  status;

    if (controller->GpioNode == FDT_CONTROLLER_NONE) {
        return OS_EOK;
    }

    // The registration points into the controller record, so a node that
    // still has users must keep both.
    users = DmGpioLinesUsers(controller);
    if (users != 0) {
        WARNING("DmGpioLinesUnregister: GPIO node %u still has %u users of its lines (%u)",
                controller->GpioNode, users, OS_EBUSY);
        return OS_EBUSY;
    }

    status = DmDependencyUnregister(controller->GpioNode, FdtPlatformGpio);
    if (status != OS_EOK && status != OS_ENOENT) {
        ERROR("DmGpioLinesUnregister: GPIO node %u could not be unregistered for its lines (%u)",
              controller->GpioNode, status);
        return status;
    }

    // OS_ENOENT means the node has no registration, so nothing points into
    // the record for it.
    if (status == OS_ENOENT) {
        WARNING("DmGpioLinesUnregister: GPIO node %u was not registered for its lines", controller->GpioNode);
    }
    return OS_EOK;
}

/******************************************************************************
 * Interrupt routes of the ACPI device bus.
 *****************************************************************************/

// The route kind of a pin with a line of its own (gpio_route DIRECT in
// contracts/gpio.gr).
#define __ROUTE_DIRECT 1U

// Finds the GPIO controller of an ACPI path and counts the request that is
// about to go to it as a call in flight, under the dependency lock. The
// lock is given back on return.
static oserr_t
__GpioAcpiCallBegin(
    _In_  const char*           controller,
    _Out_ struct DmController** gpioOut)
{
    struct DmController* gpio;
    oserr_t              status;

    DmDependencyLock();
    gpio = DmControllerFindAcpi(controller, DEVICE_CONTROLLER_GPIO);
    if (gpio == NULL) {
        DmDependencyUnlock();
        return OS_ENOENT;
    }

    status = DmControllerCallBegin(gpio);
    DmDependencyUnlock();
    if (status != OS_EOK) {
        return status;
    }
    *gpioOut = gpio;
    return OS_EOK;
}

oserr_t
DmGpioInterruptRouteAcpi(
    _In_  const char* controller,
    _In_  uint32_t    pin,
    _In_  uint32_t    flags,
    _Out_ uint32_t*   resourceIndex)
{
    struct DmController* gpio;
    uint32_t             kind;
    uint32_t             index;
    oserr_t              status;

    // The query holds no user of the controller, so it is counted as a call
    // in flight until it has returned, on every path.
    status = __GpioAcpiCallBegin(controller, &gpio);
    if (status != OS_EOK) {
        return status;
    }

    usched_mtx_lock(&gpio->OperationLock);
    status = DmControllerGpioInterruptRoute(gpio, pin, flags, &kind, &index);
    usched_mtx_unlock(&gpio->OperationLock);
    DmDependencyLock();
    DmControllerCallEnd(gpio);
    DmDependencyUnlock();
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
    struct DmController* gpio;
    oserr_t              status;

    // The pin becomes a GPIO user only once the driver has connected it, so
    // the request is counted as a call in flight until then, on every path.
    status = __GpioAcpiCallBegin(controller, &gpio);
    if (status != OS_EOK) {
        return status;
    }

    usched_mtx_lock(&gpio->OperationLock);
    status = DmControllerGpioInterruptConnect(gpio, pin, flags, line);
    usched_mtx_unlock(&gpio->OperationLock);

    DmDependencyLock();
    if (status == OS_EOK) {
        if (gpio->GpioUsers == UINT32_MAX) {
            ERROR("DmGpioInterruptConnectAcpi: GPIO controller %s has too many users", controller);
            status = OS_EOVERFLOW;
        } else {
            gpio->GpioUsers++;
        }
    }
    DmControllerCallEnd(gpio);
    DmDependencyUnlock();
    return status;
}

oserr_t
DmGpioInterruptDisconnectAcpi(
    _In_ const char* controller,
    _In_ uint32_t    pin)
{
    struct DmController* gpio;
    oserr_t              status;

    DmDependencyLock();
    gpio = DmControllerFindAcpi(controller, DEVICE_CONTROLLER_GPIO);
    if (gpio == NULL || gpio->GpioUsers == 0) {
        DmDependencyUnlock();
        ERROR("DmGpioInterruptDisconnectAcpi: GPIO controller %s has no connected pin %u", controller, pin);
        return OS_ENOENT;
    }
    DmDependencyUnlock();

    // The connected pin is a GPIO user, so the record stays while the
    // request is out. OS_ENOENT from the driver: the pin is not connected
    // there (gpio.gr). That is the answer to a retry after a disconnect whose
    // answer was lost, so the pin stops counting as a user like after OS_EOK.
    usched_mtx_lock(&gpio->OperationLock);
    status = DmControllerGpioInterruptDisconnect(gpio, pin);
    usched_mtx_unlock(&gpio->OperationLock);
    if (status == OS_ENOENT) {
        status = OS_ENOTCONNECTED;
    }
    if (status != OS_EOK && status != OS_ENOTCONNECTED) {
        return status;
    }

    DmDependencyLock();
    gpio->GpioUsers--;
    DmDependencyUnlock();
    return status;
}
