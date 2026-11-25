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
 * Devices that work as GPIO or clock controllers for other devices.
 *
 * A driver enables its device as a GPIO controller, a clock controller or
 * both. deviced then finds the controller nodes behind the device in the
 * firmware tree, limited and extended by the driver's manifest
 * ("controller-compatibles" and "clock-routes"), and:
 * - registers a clock dependency owner for every clock controller node, which
 *   forwards to the driver through the clock controller contract
 *   (controller-clock.c),
 * - forwards GPIO line requests from inside deviced to the driver through
 *   the GPIO controller contract (gpio.h and gpio.c),
 * - hands devices that waited for these owners to their drivers.
 *
 * Everything here runs with the platform bus lock held. Requests to the driver
 * wait for the answer with that lock held, see controller-calls.c.
 */

#include <ddk/devices/controller.h>
#include <ddk/utils.h>
#include <devices.h>
#include <discover.h>
#include <firmware/controllers.h>
#include <stdlib.h>

#include "private.h"
#include "controller.h"
#include "controller-private.h"
#include "dependency-private.h"
#include "prepare.h"
#include "waiting.h"

_Static_assert(DRIVER_MAX_CLOCK_ROUTES <= FDT_CONTROLLER_MAX_ROUTES,
    "every manifest clock route must fit the controller's clock nodes");
_Static_assert(DRIVER_MAX_CONTROLLER_COMPATIBLES <= FDT_CONTROLLER_MAX_COMPATIBLES,
    "every manifest controller compatible must fit the controller rules");

static void
__ControllerEnd(
    _In_ struct PlatformController* controller,
    _In_ const char*                reason)
{
    if (controller->Ended) {
        return;
    }

    controller->Ended = 1;
    WARNING("Platform: %s no longer works as a controller: %s",
            controller->Entry->Firmware.Base.Identification.Description, reason);
}

oserr_t
PlatformControllerCheckResult(
    _In_ struct PlatformController* controller,
    _In_ oserr_t                    status)
{
    // A request that could not reach the driver means the driver is gone.
    // deviced has no other notice of driver exit, so end the controller now
    // and fail later requests without trying to send them.
    if (status == OS_ECONNABORTED) {
        __ControllerEnd(controller, "its driver stopped answering");
    }
    return status;
}

static uint32_t
__ControllerUsers(
    _In_ struct PlatformController* controller)
{
    uint32_t users = controller->GpioUsers;

    for (uint32_t i = 0; i < controller->ClockNodeCount; i++) {
        users += PlatformDependencyUsers(controller->Entry->Bus, controller->ClockNodes[i].Node);
    }
    return users;
}

static void
__ControllerFree(
    _In_ struct PlatformController* controller)
{
    struct PlatformEntry* entry = controller->Entry;

    PlatformControllerClocksUnregister(controller);
    entry->Controller = NULL;
    free(controller);
}

static int
__GpioNodeTaken(
    _In_ struct PlatformBus* bus,
    _In_ uint32_t            gpioNode)
{
    struct PlatformEntry* entry;

    for (entry = bus->Entries; entry != NULL; entry = entry->Next) {
        if (entry->Controller != NULL && (entry->Controller->Kinds & DEVICE_CONTROLLER_GPIO) &&
            entry->Controller->GpioNode == gpioNode) {
            return 1;
        }
    }
    return 0;
}

/**
 * @brief The controller keys of the driver's manifest, in the form
 * FdtFindControllerNodes takes. Rules points into Manifest, Compatibles and
 * Routes, so the structure must stay in place while Rules is used.
 */
struct __ControllerManifest {
    struct DriverControllerManifest Manifest;
    const char*                     Compatibles[DRIVER_MAX_CONTROLLER_COMPATIBLES];
    struct FdtClockRouteRule        Routes[DRIVER_MAX_CLOCK_ROUTES];
    struct FdtControllerRules       Rules;
};

static oserr_t
__ControllerManifest(
    _In_  struct PlatformEntry*        entry,
    _In_  uuid_t                       driverHandle,
    _Out_ struct __ControllerManifest* manifest)
{
    struct DriverControllerManifest* keys = &manifest->Manifest;
    oserr_t                          status;

    // The rules come from the manifest of the driver the device record
    // names, never from the request. The lookup takes a lock of its own that
    // is safe to take with the bus lock held.
    status = DmDiscoverControllerManifest(driverHandle, keys);
    if (status != OS_EOK) {
        ERROR("__ControllerManifest: node %u driver %u manifest could not be read (%u)",
              entry->Firmware.FirmwareNode, driverHandle, status);
        return status;
    }

    for (uint32_t i = 0; i < keys->CompatibleCount; i++) {
        manifest->Compatibles[i] = &keys->Compatibles[i][0];
    }

    for (uint32_t i = 0; i < keys->ClockRouteCount; i++) {
        manifest->Routes[i] = (struct FdtClockRouteRule) {
            .Compatible = &keys->ClockRoutes[i].Compatible[0],
            .SourceClock = keys->ClockRoutes[i].Clock,
            .ControllerClock = keys->ClockRoutes[i].ControllerClock
        };
    }

    manifest->Rules = (struct FdtControllerRules) {
        .Compatibles = &manifest->Compatibles[0],
        .CompatibleCount = keys->CompatibleCount,
        .Routes = &manifest->Routes[0],
        .RouteCount = keys->ClockRouteCount
    };
    return OS_EOK;
}

static oserr_t
__ControllerEnable(
    _InOut_ struct PlatformEntry* entry,
    _In_    uuid_t                principal,
    _In_    uint32_t              kinds)
{
    struct PlatformController*  controller = entry->Controller;
    struct FdtControllerNodes   nodes;
    struct __ControllerManifest manifest;
    uuid_t                      driverHandle;
    int                         created = 0;
    oserr_t                     status;

    // The controller's device must stay prepared while other devices use it.
    // Preparation also proves the caller is the process that drives it.
    if (!PlatformIsActivationReady(entry)) {
        WARNING("__ControllerEnable: node %u is not prepared (%u)", entry->Firmware.FirmwareNode, OS_EBUSY);
        return OS_EBUSY;
    }

    if (!PlatformIsPreparedBy(entry, principal)) {
        ERROR("__ControllerEnable: node %u was prepared by a different principal (%u)",
              entry->Firmware.FirmwareNode, OS_EPERMISSIONS);
        return OS_EPERMISSIONS;
    }

    // An ended record is replaced, but only once nothing uses it.
    if (controller != NULL && controller->Ended) {
        if (__ControllerUsers(controller) != 0) {
            WARNING("__ControllerEnable: node %u still has users of its ended controller (%u)",
                    entry->Firmware.FirmwareNode, OS_EBUSY);
            return OS_EBUSY;
        }
        __ControllerFree(controller);
        controller = NULL;
    }

    if (controller != NULL && (controller->Kinds & kinds) != 0) {
        WARNING("__ControllerEnable: node %u already has kinds 0x%x enabled (%u)",
                entry->Firmware.FirmwareNode, controller->Kinds & kinds, OS_EEXISTS);
        return OS_EEXISTS;
    }

    // The driver endpoint names the driver whose manifest supplies the
    // controller rules. A record that exists already keeps the endpoint it
    // was made with.
    if (controller != NULL) {
        driverHandle = controller->Target.DriverHandle;
    } else {
        status = DmDeviceGetDriver(entry->DeviceId, principal, &driverHandle);
        if (status != OS_EOK) {
            ERROR("__ControllerEnable: node %u driver endpoint lookup failed (%u)",
                  entry->Firmware.FirmwareNode, status);
            return status;
        }
    }

    status = __ControllerManifest(entry, driverHandle, &manifest);
    if (status != OS_EOK) {
        return status;
    }

    status = FdtFindControllerNodes(
        entry->Bus->Tree,
        entry->Firmware.FirmwareNode,
        kinds,
        &manifest.Rules,
        &nodes
    );
    if (status != OS_EOK) {
        ERROR("__ControllerEnable: node %u has no usable controller nodes for kinds 0x%x (%u)",
              entry->Firmware.FirmwareNode, kinds, status);
        return status;
    }

    if ((kinds & DEVICE_CONTROLLER_GPIO) && __GpioNodeTaken(entry->Bus, nodes.GpioNode)) {
        ERROR("__ControllerEnable: GPIO controller node %u is already enabled by another device (%u)",
              nodes.GpioNode, OS_EEXISTS);
        return OS_EEXISTS;
    }

    if (controller == NULL) {
        controller = calloc(1, sizeof(struct PlatformController));
        if (controller == NULL) {
            ERROR("__ControllerEnable: node %u could not allocate its controller (%u)",
                  entry->Firmware.FirmwareNode, OS_EOOM);
            return OS_EOOM;
        }

        controller->Entry = entry;
        controller->Target.DriverHandle = driverHandle;
        controller->Target.DeviceId = entry->DeviceId;
        controller->Principal = principal;
        controller->GpioNode = FDT_CONTROLLER_NONE;
        created = 1;
    }

    if (kinds & DEVICE_CONTROLLER_CLOCK) {
        status = PlatformControllerClocksRegister(controller, &nodes);
        if (status != OS_EOK) {
            if (created) {
                free(controller);
            }
            return status;
        }
    }

    if (kinds & DEVICE_CONTROLLER_GPIO) {
        controller->GpioNode = nodes.GpioNode;
    }

    controller->Kinds |= kinds;
    entry->Controller = controller;
    NOTICE("Platform: %s works as a controller (gpio node %u, %u clock nodes)",
           entry->Firmware.Base.Identification.Description,
           controller->GpioNode, controller->ClockNodeCount);

    // Devices that only waited for these owners can now go to their drivers.
    PlatformWaitingReleaseLocked(entry->Bus);
    return OS_EOK;
}

static oserr_t
__ControllerDisable(
    _InOut_ struct PlatformEntry* entry,
    _In_    uuid_t                principal,
    _In_    uint32_t              kinds)
{
    struct PlatformController* controller = entry->Controller;
    uint32_t                   clockUsers = 0;

    if (controller == NULL || (controller->Kinds & kinds) != kinds) {
        WARNING("__ControllerDisable: node %u does not have kinds 0x%x enabled (%u)",
                entry->Firmware.FirmwareNode, kinds, OS_ENOENT);
        return OS_ENOENT;
    }

    if (controller->Principal != principal) {
        ERROR("__ControllerDisable: node %u controller belongs to a different principal (%u)",
              entry->Firmware.FirmwareNode, OS_EPERMISSIONS);
        return OS_EPERMISSIONS;
    }

    // Check every requested kind before changing anything, so a busy kind
    // leaves the other kinds enabled as well.
    for (uint32_t i = 0; i < controller->ClockNodeCount; i++) {
        clockUsers += PlatformDependencyUsers(entry->Bus, controller->ClockNodes[i].Node);
    }

    if (((kinds & DEVICE_CONTROLLER_GPIO) && controller->GpioUsers != 0) ||
        ((kinds & DEVICE_CONTROLLER_CLOCK) && clockUsers != 0)) {
        WARNING("__ControllerDisable: node %u is still used (%u GPIO users, %u clock users) (%u)",
                entry->Firmware.FirmwareNode, controller->GpioUsers, clockUsers, OS_EBUSY);
        return OS_EBUSY;
    }

    if (kinds & DEVICE_CONTROLLER_CLOCK) {
        PlatformControllerClocksUnregister(controller);
    }

    if (kinds & DEVICE_CONTROLLER_GPIO) {
        controller->GpioNode = FDT_CONTROLLER_NONE;
    }

    controller->Kinds &= ~kinds;
    if (controller->Kinds == 0) {
        __ControllerFree(controller);
    }
    return OS_EOK;
}

oserr_t
PlatformControllerControl(
    _InOut_ struct PlatformEntry* entry,
    _In_    uuid_t                principal,
    _In_    enum OSIOCtlRequest   request,
    _In_    void*                 buffer,
    _In_    size_t                length)
{
    struct DeviceControllerRequest* body = buffer;
    oserr_t                         status;

    if (buffer == NULL || length != sizeof(struct DeviceControllerRequest)) {
        ERROR("PlatformControllerControl: node %u has invalid buffer %p length %zu (%u)",
              entry->Firmware.FirmwareNode, buffer, length, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    if (body->Kinds == 0 || (body->Kinds & ~(DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_CLOCK)) != 0) {
        ERROR("PlatformControllerControl: node %u has an invalid kinds mask 0x%x (%u)",
              entry->Firmware.FirmwareNode, body->Kinds, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    if (request == OSIOCTLREQUEST_CONTROLLER_ENABLE) {
        status = __ControllerEnable(entry, principal, body->Kinds);
    } else {
        status = __ControllerDisable(entry, principal, body->Kinds);
    }

    // Requests may have found a driver gone. Free what nobody uses any more.
    PlatformControllerCollectLocked(entry->Bus);
    return status;
}

void
PlatformControllerEndLocked(
    _InOut_ struct PlatformEntry* entry)
{
    if (entry->Controller == NULL) {
        return;
    }

    __ControllerEnd(entry->Controller, "its device is removed");
    PlatformControllerCollectLocked(entry->Bus);
}

void
PlatformControllerCollectLocked(
    _In_ struct PlatformBus* bus)
{
    struct PlatformEntry* entry;

    for (entry = bus->Entries; entry != NULL; entry = entry->Next) {
        if (entry->Controller != NULL && entry->Controller->Ended &&
            __ControllerUsers(entry->Controller) == 0) {
            __ControllerFree(entry->Controller);
        }
    }
}
