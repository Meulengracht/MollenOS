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
 * Pin state owners for the BCM2712 pin controllers.
 *
 * Vali has no driver for these pin controllers. A device that names one of
 * their pin states in "pinctrl-0" would wait for an owner for good. That is
 * the eMMC host of a Compute Module 5. Every enabled BCM2712 pin controller
 * gets an owner when the platform bus starts. The owner accepts only the
 * states that firmware/boards/bcm2712-pins.c allows to be kept as the boot
 * firmware left them: the pull of the dedicated eMMC/SD pads. Every other
 * state of the controller still has no owner, so its device keeps waiting.
 *
 * Acquiring and releasing such a state changes no hardware. The owner hands
 * out its own record as the token, and the dependency registry counts the
 * users. A pin controller driver that wants the node later must replace this
 * owner, because a node has only one owner.
 */

//#define __TRACE

#include <ddk/utils.h>
#include <firmware/boards/bcm2712-pins.h>
#include <stdlib.h>

#include <dependency/owners.h>

#include <bus/platform/records.h>
#include <bus/platform/owners/pins.h>

/**
 * @brief Owner state of one pin controller. Bus gives the firmware tree, in
 * which the owner looks at the pin state nodes that consumers name.
 */
struct PlatformPinController {
    struct PlatformPinController* Next;
    struct PlatformBus*           Bus;
    uint32_t                      Node;
    const char*                   Name;
};

static int
__PinsAccepts(
    _In_ void*                               context,
    _In_ const struct FdtPlatformDependency* dependency)
{
    struct PlatformPinController* controller = context;

    // The argument of a pin entry is the state node, see __PlatformPins in
    // firmware/bindings/dependencies.c.
    if (dependency->Kind != FdtPlatformPins || dependency->ArgumentCount != 1) {
        return 0;
    }
    return FdtBcm2712CheckKeptPinState(controller->Bus->Tree, dependency->Arguments[0]) == OS_EOK;
}

static oserr_t
__PinsAcquire(
    _In_  void*                               context,
    _In_  const struct FdtPlatformDependency* dependency,
    _Out_ void**                              token)
{
    struct PlatformPinController* controller = context;

    // The registry asks Accepts before Acquire. Check again, so a state that
    // needs a driver is never reported as set up.
    if (!__PinsAccepts(context, dependency)) {
        ERROR("__PinsAcquire: pin controller %s has no driver for this pin state (%u)",
              controller->Name, OS_ENOTSUPPORTED);
        return OS_ENOTSUPPORTED;
    }

    TRACE("__PinsAcquire: pin state node %u of %s is kept as the firmware set it",
          dependency->Arguments[0], controller->Name);

    // Nothing is switched, so the record itself is the token.
    *token = controller;
    return OS_EOK;
}

static oserr_t
__PinsRelease(
    _In_ void* context,
    _In_ void* token)
{
    struct PlatformPinController* controller = context;

    if (token != controller) {
        ERROR("__PinsRelease: pin controller %s got a token it did not hand out (%u)",
              controller->Name, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

static const struct DmDependencyOperations g_pinOperations = {
    .Acquire = __PinsAcquire,
    .Release = __PinsRelease,
    .Accepts = __PinsAccepts
};

/**
 * @brief State of the registration walk. Status holds the first error that
 * must stop bus creation, which is only an allocation failure.
 */
struct __PinsWalk {
    struct PlatformBus* Bus;
    oserr_t             Status;
};

static void
__PinsVisit(
    _In_    const struct FdtResources* nodes,
    _In_    int                        depth,
    _InOut_ void*                      context)
{
    struct __PinsWalk*            walk = context;
    const struct FdtResources*    node = &nodes[depth];
    struct PlatformPinController* controller;
    oserr_t                       status;

    if (walk->Status != OS_EOK || node->Disabled || node->ParentDisabled ||
        node->Malformed || node->ParentMalformed || !FdtBcm2712IsPinController(node)) {
        return;
    }

    controller = calloc(1, sizeof(struct PlatformPinController));
    if (controller == NULL) {
        ERROR("__PinsVisit: pin controller %s could not be allocated (%u)", node->Name, OS_EOOM);
        walk->Status = OS_EOOM;
        return;
    }

    controller->Bus = walk->Bus;
    controller->Node = node->NodeOffset;
    controller->Name = node->Name;

    usched_mtx_lock(&walk->Bus->Lock);
    DmDependencyLock();
    status = DmDependencyRegister(node->NodeOffset, FdtPlatformPins, &g_pinOperations, controller);
    DmDependencyUnlock();
    if (status == OS_EOK) {
        controller->Next = walk->Bus->PinControllers;
        walk->Bus->PinControllers = controller;
    }
    usched_mtx_unlock(&walk->Bus->Lock);

    if (status != OS_EOK) {
        ERROR("__PinsVisit: pin controller %s could not be registered (%u)", node->Name, status);
        free(controller);
        if (status == OS_EOOM) {
            walk->Status = status;
        }
        return;
    }
    NOTICE("Platform: pin controller %s has no driver, its eMMC pad pulls are kept as the firmware set them",
           node->Name);
}

oserr_t
PlatformPinControllersRegister(
    _In_ struct PlatformBus* bus)
{
    struct __PinsWalk walk = { .Bus = bus, .Status = OS_EOK };
    oserr_t           status;

    status = FdtWalkResources(bus->Tree, __PinsVisit, &walk);
    if (status != OS_EOK) {
        ERROR("PlatformPinControllersRegister: tree walk failed (%u)", status);
        return status;
    }
    return walk.Status;
}

oserr_t
PlatformPinControllersRemove(
    _In_ struct PlatformBus* bus)
{
    struct PlatformPinController* controller;
    oserr_t                       status;

    // Check every controller first, so a busy one leaves all of them in place.
    for (controller = bus->PinControllers; controller != NULL; controller = controller->Next) {
        if (DmDependencyUsers(controller->Node, FdtPlatformPins) != 0) {
            TRACE("PlatformPinControllersRemove: pin controller %s still has users", controller->Name);
            return OS_EBUSY;
        }
    }

    while (bus->PinControllers != NULL) {
        controller = bus->PinControllers;
        status = DmDependencyUnregister(controller->Node, FdtPlatformPins);
        if (status != OS_EOK) {
            ERROR("PlatformPinControllersRemove: pin controller %s could not be unregistered (%u)",
                  controller->Name, status);
            return status;
        }
        bus->PinControllers = controller->Next;
        free(controller);
    }
    return OS_EOK;
}
