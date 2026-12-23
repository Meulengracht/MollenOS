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
 * Devices that work as GPIO, clock, pin, reset, power domain or I2C
 * controllers for other devices, or as the way to the platform firmware.
 *
 * A driver enables its device as a GPIO controller, a clock controller, a pin
 * controller, a reset controller, a power domain controller, an I2C
 * controller, the way to the firmware, or any mix of them. deviced then finds
 * the controller nodes behind the device in the firmware tree, limited and
 * extended by the driver's manifest ("controller-compatibles" and
 * "clock-routes"), and:
 * - registers a clock dependency owner for every clock controller node, which
 *   forwards to the driver through the clock controller contract
 *   (clock-owner.c),
 * - registers a pin-state owner for the pin controller node, which forwards
 *   through the pin controller contract (pins-owner.c),
 * - registers a reset owner for the reset controller node, which forwards
 *   through the reset controller contract (reset-owner.c),
 * - registers a power domain owner for the power domain controller node,
 *   which forwards through the power domain controller contract
 *   (power-domain-owner.c). Both count their users in switch-owner.c,
 * - registers an I2C owner for the device's own node when it is an I2C
 *   controller (i2c-owner.c). It forwards nothing, as the drivers of the
 *   devices on the bus talk to the controller's driver themselves,
 * - forwards GPIO line requests from inside deviced to the driver through
 *   the GPIO controller contract (gpio.h and gpio.c),
 * - forwards the firmware requests of other drivers, once their bus has
 *   checked them, through the platform firmware contract (firmware.h and
 *   firmware.c). One device of the machine at a time has this kind.
 *
 * The bus of the controller's device then hands the devices that waited for
 * these owners to their drivers.
 *
 * Every function here runs with the dependency lock held, and sends no
 * request to a driver, with one exception: the disable of the pin kind
 * gives the lock back to restore pin states that a failed rollback left
 * applied (__ControllerRestorePins). See the locking rule in record.h.
 */

#include <ddk/devices/controller.h>
#include <ddk/utils.h>
#include <devices.h>
#include <drivers.h>
#include <firmware/bindings/controllers.h>
#include <stdlib.h>
#include <string.h>

#include <dependency/consumer/consumer.h>
#include <dependency/controller/controller.h>
#include <dependency/controller/record.h>
#include <dependency/owners.h>

_Static_assert(DRIVER_MAX_CLOCK_ROUTES <= FDT_CONTROLLER_MAX_ROUTES,
    "every manifest clock route must fit the controller's clock nodes");
_Static_assert(DRIVER_MAX_CONTROLLER_COMPATIBLES <= FDT_CONTROLLER_MAX_COMPATIBLES,
    "every manifest controller compatible must fit the controller rules");

// Every controller record, of every bus. A record is added when it is
// created and taken out when it is freed.
static struct DmController* g_controllers;

struct DmController*
DmControllerNext(
    _In_ struct DmController* previous)
{
    return previous == NULL ? g_controllers : previous->Next;
}

// Counts the users of every node and line of a controller.
static uint32_t
__ControllerUsers(
    _In_ const struct DmController* controller)
{
    uint32_t users = controller->GpioUsers + DmGpioLinesUsers(controller);

    if (controller->PinsNode != FDT_CONTROLLER_NONE) {
        users += DmDependencyUsers(controller->PinsNode, FdtPlatformPins);
    }
    users += DmControllerSwitchesUsers(&controller->Resets);
    users += DmControllerSwitchesUsers(&controller->PowerDomains);
    users += DmI2cUsers(controller);
    for (uint32_t i = 0; i < controller->ClockNodeCount; i++) {
        users += DmDependencyUsers(controller->ClockNodes[i].Node, FdtPlatformClock);
    }
    return users;
}

int
DmControllerInUse(
    _In_ const struct DmDependencyConsumer* consumer)
{
    return consumer->Controller != NULL && __ControllerUsers(consumer->Controller) != 0;
}

int
DmControllerServedBy(
    _In_ uuid_t driverHandle)
{
    struct DmController* controller;

    for (controller = g_controllers; controller != NULL; controller = controller->Next) {
        if (controller->State == DmControllerWorking && controller->Target.DriverHandle == driverHandle) {
            return 1;
        }
    }
    return 0;
}

// Takes a record out of g_controllers. The caller frees it.
static void
__ControllerUnlink(
    _In_ struct DmController* controller)
{
    struct DmController** link;

    for (link = &g_controllers; *link != NULL; link = &(*link)->Next) {
        if (*link == controller) {
            *link = controller->Next;
            return;
        }
    }
}

static void
__ControllerEnd(
    _In_ struct DmController* controller,
    _In_ const char*          reason)
{
    if (controller->State == DmControllerEnded) {
        return;
    }

    controller->State = DmControllerEnded;
    WARNING("Platform: %s no longer works as a controller: %s",
            controller->Consumer->Name, reason);
}

oserr_t
DmControllerEndIfDriverLost(
    _In_ struct DmController* controller,
    _In_ oserr_t              status)
{
    // A request that could not reach the driver means the driver is gone.
    // The exit event of the driver's process ends the controller as well
    // (DriverLost of the bus, which calls DmControllerEnd), but a request may
    // fail before that event has been handled. So end the controller now and
    // fail later requests without trying to send them. The caller holds
    // OperationLock and is counted as a user or a call in flight, so the
    // record stays while State changes under the dependency lock.
    if (status == OS_ECONNABORTED) {
        DmDependencyLock();
        __ControllerEnd(controller, "its driver stopped answering");
        DmDependencyUnlock();
    }
    return status;
}

int
DmControllerIsWorking(
    _In_ struct DmController* controller)
{
    int working;

    DmDependencyLock();
    working = controller->State == DmControllerWorking;
    DmDependencyUnlock();
    return working;
}

oserr_t
DmControllerCallBegin(
    _In_ struct DmController* controller)
{
    if (controller->CallsInFlight == UINT32_MAX) {
        ERROR("DmControllerCallBegin: node %u has too many requests in flight (%u)",
              controller->Consumer->Node, OS_EOVERFLOW);
        return OS_EOVERFLOW;
    }
    controller->CallsInFlight++;
    return OS_EOK;
}

void
DmControllerCallEnd(
    _In_ struct DmController* controller)
{
    if (controller->CallsInFlight == 0) {
        ERROR("DmControllerCallEnd: node %u has no request in flight to take back",
              controller->Consumer->Node);
        return;
    }
    controller->CallsInFlight--;
}

// The rule for freeing an ended record (record.h): nothing uses it (no owner
// of its nodes has users or reservations, no GPIO user) and no call is in
// flight. Needs the dependency lock.
static int
__ControllerCanBeFreed(
    _In_ struct DmController* controller)
{
    return controller->State == DmControllerEnded && __ControllerUsers(controller) == 0 &&
           controller->CallsInFlight == 0;
}

// Frees a controller record once none of its clock, pin, reset, power domain,
// GPIO and I2C nodes is registered. A registration points into the record.
// When one stays registered, the record is kept on its device as an ended
// controller. No request is sent for an ended controller, and
// DmControllerCollect frees it once its last user has left.
static oserr_t
__ControllerFree(
    _In_ struct DmController* controller)
{
    struct DmDependencyConsumer* consumer = controller->Consumer;
    oserr_t                      status;

    status = DmControllerClocksUnregister(controller);
    if (status != OS_EOK) {
        ERROR("__ControllerFree: node %u keeps its controller record, %u clock nodes are still registered (%u)",
              consumer->Node, controller->ClockNodeCount, status);
        consumer->Controller = controller;
        __ControllerEnd(controller, "its clock nodes could not be unregistered");
        return status;
    }

    status = DmControllerPinsUnregister(controller);
    if (status != OS_EOK) {
        ERROR("__ControllerFree: node %u keeps its controller record, pin node %u is still registered (%u)",
              consumer->Node, controller->PinsNode, status);
        consumer->Controller = controller;
        __ControllerEnd(controller, "its pin node could not be unregistered");
        return status;
    }

    status = DmControllerResetsUnregister(controller);
    if (status != OS_EOK) {
        ERROR("__ControllerFree: node %u keeps its controller record, reset node %u is still registered (%u)",
              consumer->Node, controller->Resets.Node, status);
        consumer->Controller = controller;
        __ControllerEnd(controller, "its reset node could not be unregistered");
        return status;
    }

    status = DmControllerPowerDomainsUnregister(controller);
    if (status != OS_EOK) {
        ERROR("__ControllerFree: node %u keeps its controller record, power domain node %u is still registered (%u)",
              consumer->Node, controller->PowerDomains.Node, status);
        consumer->Controller = controller;
        __ControllerEnd(controller, "its power domain node could not be unregistered");
        return status;
    }

    status = DmGpioLinesUnregister(controller);
    if (status != OS_EOK) {
        ERROR("__ControllerFree: node %u keeps its controller record, GPIO node %u is still registered (%u)",
              consumer->Node, controller->GpioNode, status);
        consumer->Controller = controller;
        __ControllerEnd(controller, "its GPIO node could not be unregistered");
        return status;
    }

    status = DmI2cUnregister(controller);
    if (status != OS_EOK) {
        ERROR("__ControllerFree: node %u keeps its controller record, I2C node %u is still registered (%u)",
              consumer->Node, controller->I2cNode, status);
        consumer->Controller = controller;
        __ControllerEnd(controller, "its I2C node could not be unregistered");
        return status;
    }

    consumer->Controller = NULL;
    __ControllerUnlink(controller);
    free(controller);
    return OS_EOK;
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
    _In_  struct DmDependencyConsumer* consumer,
    _In_  uuid_t                       driverHandle,
    _Out_ struct __ControllerManifest* manifest)
{
    struct DriverControllerManifest* keys = &manifest->Manifest;
    oserr_t                          status;

    // The rules come from the manifest of the driver the device record
    // names, never from the request. The lookup takes a lock of its own that
    // is safe to take with the dependency lock held.
    status = DmDriverControllerManifest(driverHandle, keys);
    if (status != OS_EOK) {
        ERROR("__ControllerManifest: node %u driver %u manifest could not be read (%u)",
              consumer->Node, driverHandle, status);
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

// Frees an ended controller record when nothing uses it, and refuses kinds
// that are enabled already. Stores NULL in controller when the ended record
// was freed.
static oserr_t
__ControllerCheckExisting(
    _In_    struct DmDependencyConsumer* consumer,
    _InOut_ struct DmController**        controller,
    _In_    uint32_t                     kinds)
{
    oserr_t status;

    // An ended record is replaced, but only once nothing uses it and no call
    // to its driver is in flight.
    if (*controller != NULL && (*controller)->State == DmControllerEnded) {
        if (!__ControllerCanBeFreed(*controller)) {
            WARNING("__ControllerCheckExisting: node %u still has users or calls in flight on its ended controller (%u)",
                    consumer->Node, OS_EBUSY);
            return OS_EBUSY;
        }

        status = __ControllerFree(*controller);
        if (status != OS_EOK) {
            return status;
        }
        *controller = NULL;
    }

    if (*controller != NULL && ((*controller)->Kinds & kinds) != 0) {
        WARNING("__ControllerCheckExisting: node %u already has kinds 0x%x enabled (%u)",
                consumer->Node, (*controller)->Kinds & kinds, OS_EEXISTS);
        return OS_EEXISTS;
    }
    return OS_EOK;
}

// Finds the driver endpoint, reads the controller rules from its manifest
// and finds the controller nodes for kinds. Refuses a GPIO node that
// another device enables already, and the firmware kind while another
// device has it. Changes nothing.
static oserr_t
__ControllerFindNodes(
    _In_  struct DmDependencyConsumer* consumer,
    _In_  uuid_t                       deviceId,
    _In_  uuid_t                       principal,
    _In_  const struct DmController*   controller,
    _In_  uint32_t                     kinds,
    _Out_ uuid_t*                      driverHandle,
    _Out_ struct FdtControllerNodes*   nodes)
{
    struct __ControllerManifest manifest;
    oserr_t                     status;

    // The driver endpoint names the driver whose manifest supplies the
    // controller rules. A record that exists already keeps the endpoint it
    // was made with.
    if (controller != NULL) {
        *driverHandle = controller->Target.DriverHandle;
    } else {
        status = DmDeviceGetDriver(deviceId, principal, driverHandle);
        if (status != OS_EOK) {
            ERROR("__ControllerFindNodes: node %u driver endpoint lookup failed (%u)",
                  consumer->Node, status);
            return status;
        }
    }

    status = __ControllerManifest(consumer, *driverHandle, &manifest);
    if (status != OS_EOK) {
        return status;
    }

    status = FdtFindControllerNodes(
        consumer->Tree,
        consumer->Node,
        kinds,
        &manifest.Rules,
        nodes
    );
    // OS_ENOENT means the node has no controller of these kinds, which the
    // driver that asked handles. Anything else is an error in the tree.
    if (status == OS_ENOENT) {
        TRACE("__ControllerFindNodes: node %u has no controller nodes for kinds 0x%x",
              consumer->Node, kinds);
        return status;
    } else if (status != OS_EOK) {
        ERROR("__ControllerFindNodes: node %u has no usable controller nodes for kinds 0x%x (%u)",
              consumer->Node, kinds, status);
        return status;
    }

    if ((kinds & DEVICE_CONTROLLER_GPIO) && DmGpioFindController(nodes->GpioNode) != NULL) {
        ERROR("__ControllerFindNodes: GPIO controller node %u is already enabled by another device (%u)",
              nodes->GpioNode, OS_EEXISTS);
        return OS_EEXISTS;
    }

    // Firmware requests must always reach the same driver, so a second
    // device cannot take them while the first one serves them.
    if ((kinds & DEVICE_CONTROLLER_FIRMWARE) && DmFirmwareFindController() != NULL) {
        ERROR("__ControllerFindNodes: node %u cannot serve firmware requests, another device already does (%u)",
              consumer->Node, OS_EEXISTS);
        return OS_EEXISTS;
    }
    return OS_EOK;
}

// Allocates a controller record for consumer with no kinds enabled, and adds
// it to g_controllers. Returns NULL when out of memory.
static struct DmController*
__ControllerCreate(
    _In_ struct DmDependencyConsumer* consumer,
    _In_ uuid_t                       deviceId,
    _In_ uuid_t                       principal,
    _In_ uuid_t                       driverHandle)
{
    struct DmController* controller;

    controller = calloc(1, sizeof(struct DmController));
    if (controller == NULL) {
        ERROR("__ControllerCreate: node %u could not allocate its controller (%u)",
              consumer->Node, OS_EOOM);
        return NULL;
    }

    usched_mtx_init(&controller->OperationLock, USCHED_MUTEX_PLAIN);
    controller->Consumer = consumer;
    controller->Target.DriverHandle = driverHandle;
    controller->Target.DeviceId = deviceId;
    controller->Principal = principal;
    controller->GpioNode = FDT_CONTROLLER_NONE;
    controller->PinsNode = FDT_CONTROLLER_NONE;
    controller->I2cNode = FDT_CONTROLLER_NONE;
    DmControllerResetsInitialize(controller);
    DmControllerPowerDomainsInitialize(controller);
    controller->Next = g_controllers;
    g_controllers = controller;
    return controller;
}

// Undoes the owner registrations of an enable that failed part way, last
// registered first. registered holds the kinds whose owners this call
// registered. A record that this call created goes away again. A failed
// registration has undone itself, so nothing of it points into the record.
// __ControllerFree checks that every registration is gone and keeps the
// record otherwise.
static void
__ControllerEnableUndo(
    _In_ struct DmDependencyConsumer* consumer,
    _In_ struct DmController*         controller,
    _In_ uint32_t                     registered,
    _In_ int                          created)
{
    oserr_t status;

    if (registered & DEVICE_CONTROLLER_GPIO) {
        status = DmGpioLinesUnregister(controller);
        if (status != OS_EOK) {
            ERROR("__ControllerEnableUndo: node %u GPIO node could not be rolled back (%u)",
                  consumer->Node, status);
        } else {
            controller->GpioNode = FDT_CONTROLLER_NONE;
        }
    }

    if (registered & DEVICE_CONTROLLER_I2C) {
        status = DmI2cUnregister(controller);
        if (status != OS_EOK) {
            ERROR("__ControllerEnableUndo: node %u I2C node could not be rolled back (%u)",
                  consumer->Node, status);
        }
    }

    if (registered & DEVICE_CONTROLLER_POWER_DOMAIN) {
        status = DmControllerPowerDomainsUnregister(controller);
        if (status != OS_EOK) {
            ERROR("__ControllerEnableUndo: node %u power domain node could not be rolled back (%u)",
                  consumer->Node, status);
        }
    }

    if (registered & DEVICE_CONTROLLER_RESET) {
        status = DmControllerResetsUnregister(controller);
        if (status != OS_EOK) {
            ERROR("__ControllerEnableUndo: node %u reset node could not be rolled back (%u)",
                  consumer->Node, status);
        }
    }

    if (registered & DEVICE_CONTROLLER_PINS) {
        status = DmControllerPinsUnregister(controller);
        if (status != OS_EOK) {
            ERROR("__ControllerEnableUndo: node %u pin node could not be rolled back (%u)",
                  consumer->Node, status);
        }
    }

    if (registered & DEVICE_CONTROLLER_CLOCK) {
        status = DmControllerClocksUnregister(controller);
        if (status != OS_EOK) {
            ERROR("__ControllerEnableUndo: node %u clock nodes could not be rolled back (%u)",
                  consumer->Node, status);
        }
    }

    if (created) {
        status = __ControllerFree(controller);
        if (status != OS_EOK) {
            ERROR("__ControllerEnableUndo: node %u controller record could not be freed (%u)",
                  consumer->Node, status);
        }
    }
}

// Steps:
// 1. Check that the caller prepared the device.
// 2. Free an ended record and refuse enabled kinds (__ControllerCheckExisting).
// 3. Find the controller nodes (__ControllerFindNodes).
// 4. Create a record when there is none (__ControllerCreate).
// 5. Register the clock nodes, the pin node, the reset node, the power
//    domain node, the I2C node and the GPIO node, and record the kinds. The
//    firmware kind needs only its bit in Kinds.
//    A failed registration undoes the ones before it
//    (__ControllerEnableUndo).
// Every check runs before a record is created. The caller releases the
// devices that waited for these controllers once this has returned, so
// they are released only after the controller is fully recorded.
static oserr_t
__ControllerEnable(
    _InOut_ struct DmDependencyConsumer* consumer,
    _In_    uuid_t                       deviceId,
    _In_    uuid_t                       principal,
    _In_    uint32_t                     kinds)
{
    struct DmController*      controller = consumer->Controller;
    struct FdtControllerNodes nodes;
    uuid_t                    driverHandle;
    uint32_t                  registered = 0;
    int                       created = 0;
    oserr_t                   status;

    // The controller's device must stay prepared while other devices use it.
    // Preparation also proves the caller is the process that drives it.
    status = DmConsumerRequirePreparedBy(consumer, principal, "controller enable");
    if (status != OS_EOK) {
        return status;
    }

    status = __ControllerCheckExisting(consumer, &controller, kinds);
    if (status != OS_EOK) {
        return status;
    }

    status = __ControllerFindNodes(consumer, deviceId, principal, controller, kinds, &driverHandle, &nodes);
    if (status != OS_EOK) {
        return status;
    }

    if (controller == NULL) {
        controller = __ControllerCreate(consumer, deviceId, principal, driverHandle);
        if (controller == NULL) {
            return OS_EOOM;
        }
        created = 1;
    }

    if (kinds & DEVICE_CONTROLLER_CLOCK) {
        status = DmControllerClocksRegister(controller, &nodes);
        if (status != OS_EOK) {
            __ControllerEnableUndo(consumer, controller, registered, created);
            return status;
        }
        registered |= DEVICE_CONTROLLER_CLOCK;
    }

    if (kinds & DEVICE_CONTROLLER_PINS) {
        status = DmControllerPinsRegister(controller, &nodes);
        if (status != OS_EOK) {
            __ControllerEnableUndo(consumer, controller, registered, created);
            return status;
        }
        registered |= DEVICE_CONTROLLER_PINS;
    }

    if (kinds & DEVICE_CONTROLLER_RESET) {
        status = DmControllerResetsRegister(controller, &nodes);
        if (status != OS_EOK) {
            __ControllerEnableUndo(consumer, controller, registered, created);
            return status;
        }
        registered |= DEVICE_CONTROLLER_RESET;
    }

    if (kinds & DEVICE_CONTROLLER_POWER_DOMAIN) {
        status = DmControllerPowerDomainsRegister(controller, &nodes);
        if (status != OS_EOK) {
            __ControllerEnableUndo(consumer, controller, registered, created);
            return status;
        }
        registered |= DEVICE_CONTROLLER_POWER_DOMAIN;
    }

    if (kinds & DEVICE_CONTROLLER_I2C) {
        status = DmI2cRegister(controller, &nodes);
        if (status != OS_EOK) {
            __ControllerEnableUndo(consumer, controller, registered, created);
            return status;
        }
        registered |= DEVICE_CONTROLLER_I2C;
    }

    // The GPIO line owner is registered last. Devices that name lines of the
    // node wait for it, and are released once this enable has returned.
    if (kinds & DEVICE_CONTROLLER_GPIO) {
        status = DmGpioLinesRegister(controller, nodes.GpioNode);
        if (status != OS_EOK) {
            __ControllerEnableUndo(consumer, controller, registered, created);
            return status;
        }
        controller->GpioNode = nodes.GpioNode;
        registered |= DEVICE_CONTROLLER_GPIO;
    }

    controller->Kinds |= kinds;
    consumer->Controller = controller;
    NOTICE("Platform: %s works as a controller (gpio node %u, %u clock nodes, pin node %u, reset node %u, "
           "power domain node %u, i2c node %u, firmware requests %s)",
           consumer->Name,
           controller->GpioNode, controller->ClockNodeCount, controller->PinsNode, controller->Resets.Node,
           controller->PowerDomains.Node, controller->I2cNode,
           (controller->Kinds & DEVICE_CONTROLLER_FIRMWARE) ? "yes" : "no");
    return OS_EOK;
}

// Restores the pin states that a failed rollback left applied, before the
// pin kind is disabled. That sends requests to the driver, so the dependency
// lock is given back for them, and the record is counted as a call in flight
// so it stays meanwhile. The caller checks the users again afterwards: a
// device may have reserved a pin state while the lock was given back.
static oserr_t
__ControllerRestorePins(
    _In_ struct DmController* controller)
{
    oserr_t status;

    status = DmControllerCallBegin(controller);
    if (status != OS_EOK) {
        return status;
    }

    DmDependencyUnlock();
    usched_mtx_lock(&controller->OperationLock);
    status = DmControllerPinsRestorePending(controller);
    usched_mtx_unlock(&controller->OperationLock);
    DmDependencyLock();
    DmControllerCallEnd(controller);
    return status;
}

static oserr_t
__ControllerDisable(
    _InOut_ struct DmDependencyConsumer* consumer,
    _In_    uuid_t                       principal,
    _In_    uint32_t                     kinds)
{
    struct DmController* controller = consumer->Controller;
    oserr_t              status;

    if (controller == NULL || (controller->Kinds & kinds) != kinds) {
        WARNING("__ControllerDisable: node %u does not have kinds 0x%x enabled (%u)",
                consumer->Node, kinds, OS_ENOENT);
        return OS_ENOENT;
    }

    if (controller->Principal != principal) {
        ERROR("__ControllerDisable: node %u controller belongs to a different principal (%u)",
              consumer->Node, OS_EPERMISSIONS);
        return OS_EPERMISSIONS;
    }

    // Pin states that a failed rollback left applied are restored first,
    // without the dependency lock. The checks below run after it, as the
    // record may have changed meanwhile.
    if ((kinds & DEVICE_CONTROLLER_PINS) && DmControllerPinsHasPending(controller)) {
        status = __ControllerRestorePins(controller);
        if (status != OS_EOK) {
            return status;
        }
    }

    // A call to the driver that no user covers, such as an interrupt route
    // query, still reads the record, which the last disable frees.
    if (controller->CallsInFlight != 0) {
        WARNING("__ControllerDisable: node %u has %u calls in flight (%u)",
                consumer->Node, controller->CallsInFlight, OS_EBUSY);
        return OS_EBUSY;
    }

    // A busy kind must leave the other kinds enabled as well, so all of them
    // are checked before anything changes. The GPIO, pin, reset, power domain
    // and I2C users are checked here. The clock users are checked by
    // DmControllerClocksUnregister, which changes nothing when a clock is
    // still held.
    if ((kinds & DEVICE_CONTROLLER_GPIO) &&
        (controller->GpioUsers != 0 || DmGpioLinesUsers(controller) != 0)) {
        WARNING("__ControllerDisable: node %u still has %u GPIO users and %u users of its lines (%u)",
                consumer->Node, controller->GpioUsers, DmGpioLinesUsers(controller), OS_EBUSY);
        return OS_EBUSY;
    }

    if ((kinds & DEVICE_CONTROLLER_PINS) && controller->PinsNode != FDT_CONTROLLER_NONE) {
        uint32_t pinUsers = DmDependencyUsers(controller->PinsNode, FdtPlatformPins);

        if (pinUsers != 0) {
            WARNING("__ControllerDisable: node %u still has %u pin users (%u)",
                    consumer->Node, pinUsers, OS_EBUSY);
            return OS_EBUSY;
        }
    }

    if ((kinds & DEVICE_CONTROLLER_RESET) && DmControllerSwitchesUsers(&controller->Resets) != 0) {
        WARNING("__ControllerDisable: node %u still has %u reset users (%u)",
                consumer->Node, DmControllerSwitchesUsers(&controller->Resets), OS_EBUSY);
        return OS_EBUSY;
    }

    if ((kinds & DEVICE_CONTROLLER_POWER_DOMAIN) && DmControllerSwitchesUsers(&controller->PowerDomains) != 0) {
        WARNING("__ControllerDisable: node %u still has %u power domain users (%u)",
                consumer->Node, DmControllerSwitchesUsers(&controller->PowerDomains), OS_EBUSY);
        return OS_EBUSY;
    }

    // An ACPI controller has no I2C node and so no users that are counted.
    if ((kinds & DEVICE_CONTROLLER_I2C) && DmI2cUsers(controller) != 0) {
        WARNING("__ControllerDisable: node %u still has %u I2C users (%u)",
                consumer->Node, DmI2cUsers(controller), OS_EBUSY);
        return OS_EBUSY;
    }

    if (kinds & DEVICE_CONTROLLER_CLOCK) {
        status = DmControllerClocksUnregister(controller);
        if (status != OS_EOK) {
            return status;
        }
    }

    if (kinds & DEVICE_CONTROLLER_PINS) {
        status = DmControllerPinsUnregister(controller);
        if (status != OS_EOK) {
            return status;
        }
    }

    if (kinds & DEVICE_CONTROLLER_RESET) {
        status = DmControllerResetsUnregister(controller);
        if (status != OS_EOK) {
            return status;
        }
    }

    if (kinds & DEVICE_CONTROLLER_POWER_DOMAIN) {
        status = DmControllerPowerDomainsUnregister(controller);
        if (status != OS_EOK) {
            return status;
        }
    }

    if (kinds & DEVICE_CONTROLLER_GPIO) {
        status = DmGpioLinesUnregister(controller);
        if (status != OS_EOK) {
            return status;
        }
        controller->GpioNode = FDT_CONTROLLER_NONE;
    }

    if (kinds & DEVICE_CONTROLLER_I2C) {
        status = DmI2cUnregister(controller);
        if (status != OS_EOK) {
            return status;
        }
    }

    controller->Kinds &= ~kinds;
    if (controller->Kinds == 0) {
        status = __ControllerFree(controller);
        if (status != OS_EOK) {
            return status;
        }
    }
    return OS_EOK;
}

oserr_t
DmControllerControl(
    _InOut_ struct DmDependencyConsumer* consumer,
    _In_    uuid_t                       deviceId,
    _In_    uuid_t                       principal,
    _In_    enum OSIOCtlRequest          request,
    _In_    void*                        buffer,
    _In_    size_t                       length)
{
    struct DeviceControllerRequest* body = buffer;
    oserr_t                         status;

    if (buffer == NULL || length != sizeof(struct DeviceControllerRequest)) {
        ERROR("DmControllerControl: node %u has invalid buffer %p length %zu (%u)",
              consumer->Node, buffer, length, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    if (body->Kinds == 0 || (body->Kinds & ~DM_CONTROLLER_TREE_KINDS) != 0) {
        ERROR("DmControllerControl: node %u has an invalid kinds mask 0x%x (%u)",
              consumer->Node, body->Kinds, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    // The bus of the device frees ended records that nobody uses any more
    // after every request (DmControllerCollect), this one included.
    if (request == OSIOCTLREQUEST_CONTROLLER_ENABLE) {
        status = __ControllerEnable(consumer, deviceId, principal, body->Kinds);
    } else {
        status = __ControllerDisable(consumer, principal, body->Kinds);
    }
    return status;
}

oserr_t
DmControllerI2cTarget(
    _In_  uint32_t node,
    _Out_ uuid_t*  deviceId,
    _Out_ uuid_t*  driverHandle)
{
    struct DmController* controller;

    // One device at most has the I2C kind for a node (DmI2cRegister). Its
    // record stays while a device uses it, also after it has ended, and no
    // transfer may go to it then.
    for (controller = g_controllers; controller != NULL; controller = controller->Next) {
        if (controller->I2cNode == node && controller->State == DmControllerWorking) {
            *deviceId = controller->Target.DeviceId;
            *driverHandle = controller->Target.DriverHandle;
            return OS_EOK;
        }
    }
    return OS_ENOENT;
}

void
DmControllerEnd(
    _InOut_ struct DmDependencyConsumer* consumer)
{
    if (consumer->Controller == NULL) {
        return;
    }

    __ControllerEnd(consumer->Controller, "its device is removed or its driver has ended");
    DmControllerCollect();
}

void
DmControllerCollect(void)
{
    struct DmController* controller;
    struct DmController* next;
    oserr_t              status;

    // A record that is freed leaves the list, so its successor is read first.
    for (controller = g_controllers; controller != NULL; controller = next) {
        next = controller->Next;
        if (!__ControllerCanBeFreed(controller)) {
            continue;
        }

        // A record that could not be freed stays ended on its device, and
        // the next call tries again.
        status = __ControllerFree(controller);
        if (status != OS_EOK) {
            WARNING("DmControllerCollect: node %u ended controller could not be freed yet (%u)",
                    controller->Consumer->Node, status);
        }
    }
}

/******************************************************************************
 * Controllers of the ACPI device bus (stage N3 of docs/acpi-input-design.md).
 *****************************************************************************/

// The kinds a device of the ACPI device bus may enable. Clocks, pin states,
// reset lines, power domains and the firmware have no ACPI description that
// deviced could use.
#define __CONTROLLER_ACPI_KINDS (DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_I2C)

struct DmController*
DmControllerFindAcpi(
    _In_ const char* path,
    _In_ uint32_t    kind)
{
    struct DmController* controller;

    for (controller = g_controllers; controller != NULL; controller = controller->Next) {
        if (controller->AcpiPath != NULL && (controller->Kinds & kind) != 0 &&
            strcmp(controller->AcpiPath, path) == 0) {
            return controller;
        }
    }
    return NULL;
}

// Steps:
// 1. Free an ended record and refuse enabled kinds (__ControllerCheckExisting).
// 2. Refuse a kind that another device enabled for the same path. Two
//    devices never have one path, so this only catches a record that was
//    not freed.
// 3. Find the driver endpoint and create a record when there is none.
// 4. Record the kinds.
// The bus checks that the device is prepared before it calls this, and
// releases the devices that waited for the controller after it returned.
static oserr_t
__ControllerEnableAcpi(
    _InOut_ struct DmDependencyConsumer* consumer,
    _In_    const char*                  path,
    _In_    uuid_t                       deviceId,
    _In_    uuid_t                       principal,
    _In_    uint32_t                     kinds)
{
    struct DmController* controller = consumer->Controller;
    struct DmController* other;
    uuid_t               driverHandle;
    oserr_t              status;

    status = __ControllerCheckExisting(consumer, &controller, kinds);
    if (status != OS_EOK) {
        return status;
    }

    other = DmControllerFindAcpi(path, kinds);
    if (other != NULL && other != controller && other->State == DmControllerWorking) {
        ERROR("__ControllerEnableAcpi: %s already has a controller of kinds 0x%x (%u)",
              path, other->Kinds & kinds, OS_EEXISTS);
        return OS_EEXISTS;
    }

    if (controller == NULL) {
        status = DmDeviceGetDriver(deviceId, principal, &driverHandle);
        if (status != OS_EOK) {
            ERROR("__ControllerEnableAcpi: %s driver endpoint lookup failed (%u)", path, status);
            return status;
        }

        controller = __ControllerCreate(consumer, deviceId, principal, driverHandle);
        if (controller == NULL) {
            return OS_EOOM;
        }
        controller->AcpiPath = path;
    }

    controller->Kinds |= kinds;
    consumer->Controller = controller;
    NOTICE("acpi: %s works as a controller (gpio %s, i2c %s)", path,
           (controller->Kinds & DEVICE_CONTROLLER_GPIO) ? "yes" : "no",
           (controller->Kinds & DEVICE_CONTROLLER_I2C) ? "yes" : "no");
    return OS_EOK;
}

oserr_t
DmControllerControlAcpi(
    _InOut_ struct DmDependencyConsumer* consumer,
    _In_    const char*                  path,
    _In_    uuid_t                       deviceId,
    _In_    uuid_t                       principal,
    _In_    enum OSIOCtlRequest          request,
    _In_    void*                        buffer,
    _In_    size_t                       length)
{
    struct DeviceControllerRequest* body = buffer;

    if (buffer == NULL || length != sizeof(struct DeviceControllerRequest)) {
        ERROR("DmControllerControlAcpi: %s has invalid buffer %p length %zu (%u)",
              path, buffer, length, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    if (body->Kinds == 0 || (body->Kinds & ~DM_CONTROLLER_KNOWN_KINDS) != 0) {
        ERROR("DmControllerControlAcpi: %s has an invalid kinds mask 0x%x (%u)",
              path, body->Kinds, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    if ((body->Kinds & ~__CONTROLLER_ACPI_KINDS) != 0) {
        ERROR("DmControllerControlAcpi: %s can't work as a controller of kinds 0x%x on the ACPI bus (%u)",
              path, body->Kinds & ~__CONTROLLER_ACPI_KINDS, OS_ENOTSUPPORTED);
        return OS_ENOTSUPPORTED;
    }

    if (request == OSIOCTLREQUEST_CONTROLLER_ENABLE) {
        return __ControllerEnableAcpi(consumer, path, deviceId, principal, body->Kinds);
    }
    return __ControllerDisable(consumer, principal, body->Kinds);
}

oserr_t
DmControllerAcpiTarget(
    _In_  const char* path,
    _In_  uint32_t    kind,
    _Out_ uuid_t*     deviceId,
    _Out_ uuid_t*     driverHandle)
{
    struct DmController* controller = DmControllerFindAcpi(path, kind);

    if (controller == NULL || controller->State != DmControllerWorking) {
        return OS_ENOENT;
    }
    *deviceId = controller->Target.DeviceId;
    *driverHandle = controller->Target.DriverHandle;
    return OS_EOK;
}
