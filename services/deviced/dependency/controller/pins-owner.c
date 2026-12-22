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
 * The pin-state owner of a controller's device.
 *
 * Decodes generic device-tree pin-state nodes (bindings/pins.c) and sends
 * each pin setting to the controller driver through contracts/pins.gr. Users
 * are counted per pin-state node, and each pin name may belong to only one
 * active or pending state at a time.
 *
 * The owner operations hold the controller's OperationLock, which protects
 * the list of pin states (record.h). Code that holds only the dependency
 * lock touches the list only while the pin node has no users and no
 * reservations, because no operation runs then.
 */

#include <ddk/utils.h>
#include <stdlib.h>
#include <string.h>

#include <dependency/controller/calls.h>
#include <dependency/controller/record.h>
#include <dependency/owners.h>

static struct DmControllerPinState*
__FindPinState(
    _In_ struct DmController* controller,
    _In_ uint32_t             stateNode)
{
    struct DmControllerPinState* state;

    for (state = controller->PinStates; state != NULL; state = state->Next) {
        if (state->Node == stateNode) {
            return state;
        }
    }
    return NULL;
}

static void
__FreePinState(
    _InOut_ struct DmController*         controller,
    _In_    struct DmControllerPinState* state)
{
    struct DmControllerPinState** link;

    for (link = &controller->PinStates; *link != NULL; link = &(*link)->Next) {
        if (*link == state) {
            *link = state->Next;
            break;
        }
    }
    free(state);
}

static int
__HasPinConflict(
    _In_ const struct DmController* controller,
    _In_ const struct FdtPinState*  decoded)
{
    const struct DmControllerPinState* state;

    for (state = controller->PinStates; state != NULL; state = state->Next) {
        for (uint32_t i = 0; i < state->State.Count; i++) {
            for (uint32_t j = 0; j < decoded->Count; j++) {
                if (strcmp(state->State.Pins[i].Pin, decoded->Pins[j].Pin) == 0) {
                    WARNING("__HasPinConflict: pin \"%s\" is already held by state %u",
                            decoded->Pins[j].Pin, state->Node);
                    return 1;
                }
            }
        }
    }
    return 0;
}

// Restores the applied pins of a state, last applied first. Needs
// OperationLock and not the dependency lock. An ended controller gets no
// request: its pins count as restored.
static oserr_t
__RestoreApplied(
    _InOut_ struct DmController*         controller,
    _InOut_ struct DmControllerPinState* state)
{
    oserr_t status;

    while (state->AppliedCount != 0 && DmControllerIsWorking(controller)) {
        const struct FdtPinSetting* setting = &state->State.Pins[state->AppliedCount - 1U];

        status = DmControllerPinsRestore(controller, setting->Pin);
        if (status != OS_EOK && DmControllerIsWorking(controller)) {
            ERROR("__RestoreApplied: pin \"%s\" of state %u could not be restored (%u)",
                  setting->Pin, state->Node, status);
            return status;
        }
        state->AppliedCount--;
    }

    if (!DmControllerIsWorking(controller)) {
        state->AppliedCount = 0;
    }
    return OS_EOK;
}

static int
__CtrlPinsAccepts(
    _In_ void*                               context,
    _In_ const struct FdtPlatformDependency* dependency)
{
    struct DmController* controller = context;

    if (controller->State != DmControllerWorking) {
        return 0;
    }

    return dependency->Kind == FdtPlatformPins && dependency->ArgumentCount == 1;
}

// The acquire of a pin state. Needs OperationLock, see __CtrlPinsAcquire.
static oserr_t
__PinsAcquireLocked(
    _In_  struct DmController*                controller,
    _In_  const struct FdtPlatformDependency* dependency,
    _Out_ void**                              token)
{
    struct DmControllerPinState* state;
    struct FdtPinState           decoded;
    uint32_t                     stateNode;
    oserr_t                      status;
    oserr_t                      cleanup;

    if (!DmControllerIsWorking(controller)) {
        return OS_ENOTCONNECTED;
    }

    if (dependency->Kind != FdtPlatformPins || dependency->ArgumentCount != 1) {
        ERROR("__PinsAcquire: pin node %u does not handle this dependency", controller->PinsNode);
        return OS_ENOTSUPPORTED;
    }

    stateNode = dependency->Arguments[0];
    state = __FindPinState(controller, stateNode);
    if (state != NULL && state->Users != 0) {
        if (state->Users == UINT32_MAX) {
            ERROR("__PinsAcquire: pin state %u has too many users", stateNode);
            return OS_EOVERFLOW;
        }
        state->Users++;
        *token = state;
        return OS_EOK;
    }

    // A state with zero users was left behind by a failed rollback or restore.
    if (state != NULL) {
        status = __RestoreApplied(controller, state);
        if (status != OS_EOK) {
            return DmOwnerDriverResult(status);
        }
        __FreePinState(controller, state);
    }

    status = FdtPinStateDecode(controller->Consumer->Tree, stateNode, &decoded);
    if (status != OS_EOK) {
        return status;
    }

    if (__HasPinConflict(controller, &decoded)) {
        return OS_EBUSY;
    }

    state = calloc(1, sizeof(struct DmControllerPinState));
    if (state == NULL) {
        ERROR("__PinsAcquire: pin state %u could not be allocated", stateNode);
        return OS_EOOM;
    }

    state->Node = stateNode;
    state->State = decoded;
    state->Next = controller->PinStates;
    controller->PinStates = state;

    for (uint32_t i = 0; i < state->State.Count; i++) {
        const struct FdtPinSetting* setting = &state->State.Pins[i];

        status = DmControllerPinsApply(
            controller,
            setting->Pin,
            setting->Function,
            (uint32_t)setting->Bias
        );
        if (status != OS_EOK) {
            ERROR("__PinsAcquire: pin \"%s\" of state %u failed (%u)",
                  setting->Pin, stateNode, status);
            cleanup = __RestoreApplied(controller, state);
            if (cleanup != OS_EOK) {
                return DmOwnerDriverResult(cleanup);
            }
            __FreePinState(controller, state);
            return DmOwnerDriverResult(status);
        }
        state->AppliedCount++;
    }

    state->Users = 1;
    *token = state;
    return OS_EOK;
}

// The owner's Acquire. The whole acquire runs under OperationLock, so two
// devices that name the same state apply it once.
static oserr_t
__CtrlPinsAcquire(
    _In_  void*                               context,
    _In_  const struct FdtPlatformDependency* dependency,
    _Out_ void**                              token)
{
    struct DmController* controller = context;
    oserr_t              status;

    usched_mtx_lock(&controller->OperationLock);
    status = __PinsAcquireLocked(controller, dependency, token);
    usched_mtx_unlock(&controller->OperationLock);
    return status;
}

static oserr_t
__CtrlPinsRelease(
    _In_ void* context,
    _In_ void* token)
{
    struct DmController*         controller = context;
    struct DmControllerPinState* state = token;
    oserr_t                      status = OS_EOK;

    usched_mtx_lock(&controller->OperationLock);
    if (state->Users > 1) {
        state->Users--;
    } else {
        status = __RestoreApplied(controller, state);
        if (status == OS_EOK) {
            __FreePinState(controller, state);
        }
    }
    usched_mtx_unlock(&controller->OperationLock);
    return status;
}

static const struct DmDependencyOperations g_controllerPinOperations = {
    .Acquire = __CtrlPinsAcquire,
    .Release = __CtrlPinsRelease,
    .Accepts = __CtrlPinsAccepts
};

oserr_t
DmControllerPinsRegister(
    _In_ struct DmController*             controller,
    _In_ const struct FdtControllerNodes* nodes)
{
    oserr_t status;

    status = DmDependencyRegister(nodes->PinsNode, FdtPlatformPins, &g_controllerPinOperations, controller);
    if (status != OS_EOK) {
        ERROR("DmControllerPinsRegister: pin node %u could not be registered (%u)",
              nodes->PinsNode, status);
        return status;
    }

    controller->PinsNode = nodes->PinsNode;
    return OS_EOK;
}

oserr_t
DmControllerPinsUnregister(
    _In_ struct DmController* controller)
{
    uint32_t node = controller->PinsNode;
    uint32_t users;
    oserr_t  status;

    if (node == FDT_CONTROLLER_NONE) {
        return OS_EOK;
    }

    users = DmDependencyUsers(node, FdtPlatformPins);
    if (users != 0) {
        WARNING("DmControllerPinsUnregister: pin node %u still has %u users (%u)",
                node, users, OS_EBUSY);
        return OS_EBUSY;
    }

    // A working controller restores its applied pins first, without the
    // dependency lock (DmControllerPinsRestorePending). One that still has
    // some applied keeps its pin node. An ended controller gets no request,
    // so its states only go.
    for (struct DmControllerPinState* state = controller->PinStates; state != NULL; state = state->Next) {
        if (state->AppliedCount != 0 && controller->State == DmControllerWorking) {
            WARNING("DmControllerPinsUnregister: pin node %u state %u still has %u pins applied (%u)",
                    node, state->Node, state->AppliedCount, OS_EBUSY);
            return OS_EBUSY;
        }
    }

    while (controller->PinStates != NULL) {
        __FreePinState(controller, controller->PinStates);
    }

    status = DmDependencyUnregister(node, FdtPlatformPins);
    if (status != OS_EOK && status != OS_ENOENT) {
        ERROR("DmControllerPinsUnregister: pin node %u could not be unregistered (%u)", node, status);
        return status;
    }

    if (status == OS_ENOENT) {
        WARNING("DmControllerPinsUnregister: pin node %u was not registered", node);
    }
    controller->PinsNode = FDT_CONTROLLER_NONE;
    return OS_EOK;
}

int
DmControllerPinsHasPending(
    _In_ struct DmController* controller)
{
    if (controller->PinsNode == FDT_CONTROLLER_NONE ||
        DmDependencyUsers(controller->PinsNode, FdtPlatformPins) != 0) {
        return 0;
    }

    for (struct DmControllerPinState* state = controller->PinStates; state != NULL; state = state->Next) {
        if (state->AppliedCount != 0) {
            return 1;
        }
    }
    return 0;
}

oserr_t
DmControllerPinsRestorePending(
    _In_ struct DmController* controller)
{
    struct DmControllerPinState* state = controller->PinStates;
    struct DmControllerPinState* next;
    oserr_t                      status;

    // Only states without users are left in the list by a failed rollback.
    // A state that a device holds is restored by its release.
    while (state != NULL) {
        next = state->Next;
        if (state->Users == 0) {
            status = __RestoreApplied(controller, state);
            if (status != OS_EOK) {
                return status;
            }
            __FreePinState(controller, state);
        }
        state = next;
    }
    return OS_EOK;
}
