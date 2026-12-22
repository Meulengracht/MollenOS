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
 * The clock owner of a controller's device.
 *
 * Every clock controller node behind an enabled controller gets one dependency
 * owner. Its operations forward to the controller driver through the clock
 * controller contract. They count the users of each clock, so a clock that
 * deviced started is stopped again when its last user is gone. Rates are not
 * counted: a minimum rate request only ever raises a clock, so the owner
 * keeps no record of it and nothing lowers the clock again.
 *
 * Every operation holds the controller's OperationLock, which protects the
 * clock slots (record.h). The first-user check, the probe, the switch-on and
 * the count therefore stay one unit, and two devices that acquire the same
 * clock at the same time cause one probe and one switch-on.
 */

#include <ddk/utils.h>

#include <dependency/controller/calls.h>
#include <dependency/controller/record.h>
#include <dependency/owners.h>

static struct DmControllerClockState*
__ClockState(
    _In_ struct DmController* controller,
    _In_ uint32_t             clock)
{
    struct DmControllerClockState* unused = NULL;

    for (uint32_t i = 0; i < DM_CONTROLLER_MAX_CLOCKS; i++) {
        struct DmControllerClockState* state = &controller->Clocks[i];

        if (state->State != DmControllerClockFree && state->Clock == clock) {
            return state;
        }
        if (state->State == DmControllerClockFree && unused == NULL) {
            unused = state;
        }
    }

    // Taking a free slot here is harmless, because a failed first acquire
    // leaves the slot free again.
    if (unused != NULL) {
        unused->Clock = clock;
        unused->State = DmControllerClockFree;
    }
    return unused;
}

// Tells whether a clock node handles the clock a dependency names. A routed
// node handles only the clock its manifest route names. Needs no lock.
static int
__ClockSelects(
    _In_ const struct DmControllerClockNode* node,
    _In_ const struct FdtPlatformDependency* dependency)
{
    if (dependency->ArgumentCount != 1) {
        return 0;
    }
    if (node->Routed) {
        return dependency->Arguments[0] == node->SourceClock;
    }
    return 1;
}

// The owner's Accepts. DmDependencyFindOwner calls it with the dependency
// lock held, which protects State.
static int
__ClockAccepts(
    _In_ void*                               context,
    _In_ const struct FdtPlatformDependency* dependency)
{
    struct DmControllerClockNode* node = context;

    if (node->Controller->State == DmControllerEnded) {
        return 0;
    }
    return __ClockSelects(node, dependency);
}

// The acquire of a clock. Needs OperationLock, see __ClockAcquire.
static oserr_t
__ClockAcquireLocked(
    _In_  struct DmControllerClockNode*       node,
    _In_  const struct FdtPlatformDependency* dependency,
    _Out_ void**                              token)
{
    struct DmController*           controller = node->Controller;
    struct DmControllerClockState* state;
    uint32_t                       clock;
    int                            enabled;
    oserr_t                        status;

    if (!DmControllerIsWorking(controller)) {
        return OS_ENOTCONNECTED;
    }

    if (!__ClockSelects(node, dependency)) {
        ERROR("__ClockAcquire: clock node %u does not handle this clock", node->Node);
        return OS_ENOTSUPPORTED;
    }

    clock = node->Routed ? node->ControllerClock : dependency->Arguments[0];
    state = __ClockState(controller, clock);
    if (state == NULL) {
        ERROR("__ClockAcquire: clock node %u has more than %u clocks in use",
              node->Node, (uint32_t)DM_CONTROLLER_MAX_CLOCKS);
        return OS_ENOTSUPPORTED;
    }

    if (state->Users == UINT32_MAX) {
        ERROR("__ClockAcquire: clock node %u clock %u has too many users", node->Node, clock);
        return OS_EOVERFLOW;
    }

    // Only the first user looks at the clock. Later users share its state.
    // The slot leaves DmControllerClockFree only once nothing can fail.
    if (state->State == DmControllerClockFree) {
        // A driver reads OS_ENOTSUPPORTED from an owner as "the owner cannot
        // do that". A clock driver failing a request with that code has
        // failed, so DmOwnerDriverResult reports OS_EDEVFAULT.
        status = DmControllerClockGetEnabled(controller, clock, &enabled);
        if (status != OS_EOK) {
            status = DmOwnerDriverResult(status);
            ERROR("__ClockAcquire: clock %u state could not be read (%u)", clock, status);
            return status;
        }

        if (!enabled) {
            status = DmControllerClockSetEnabled(controller, clock, 1);
            if (status != OS_EOK) {
                status = DmOwnerDriverResult(status);
                ERROR("__ClockAcquire: clock %u could not be started (%u)", clock, status);
                return status;
            }
            state->State = DmControllerClockStarted;
        } else {
            state->State = DmControllerClockFoundRunning;
        }
    }

    state->Users++;
    *token = state;
    return OS_EOK;
}

static oserr_t
__ClockAcquire(
    _In_  void*                               context,
    _In_  const struct FdtPlatformDependency* dependency,
    _Out_ void**                              token)
{
    struct DmControllerClockNode* node = context;
    oserr_t                       status;

    usched_mtx_lock(&node->Controller->OperationLock);
    status = __ClockAcquireLocked(node, dependency, token);
    usched_mtx_unlock(&node->Controller->OperationLock);
    return status;
}

// The release of a clock. Needs OperationLock, see __ClockRelease.
static oserr_t
__ClockReleaseLocked(
    _In_ struct DmControllerClockNode*  node,
    _In_ struct DmControllerClockState* state)
{
    struct DmController* controller = node->Controller;
    oserr_t              status;

    // Leave the clock as the first user found it. A clock that was running
    // before deviced touched it keeps running.
    if (state->Users == 1 && state->State == DmControllerClockStarted &&
        DmControllerIsWorking(controller)) {
        // The release passes the driver's code on unchanged. It only decides
        // whether the token stays for a retry.
        status = DmControllerClockSetEnabled(controller, state->Clock, 0);

        // A gone driver cannot stop the clock any more. Finish the release so
        // the consumer can stop. Other errors keep the token for a retry.
        if (status != OS_EOK && DmControllerIsWorking(controller)) {
            ERROR("__ClockRelease: clock %u could not be stopped (%u)", state->Clock, status);
            return status;
        }
    }

    state->Users--;
    if (state->Users == 0) {
        state->State = DmControllerClockFree;
    }
    return OS_EOK;
}

static oserr_t
__ClockRelease(
    _In_ void* context,
    _In_ void* token)
{
    struct DmControllerClockNode* node = context;
    oserr_t                       status;

    usched_mtx_lock(&node->Controller->OperationLock);
    status = __ClockReleaseLocked(node, token);
    usched_mtx_unlock(&node->Controller->OperationLock);
    return status;
}

static oserr_t
__ClockRate(
    _In_  void*     context,
    _In_  void*     token,
    _Out_ uint64_t* rate)
{
    struct DmControllerClockNode*  node = context;
    struct DmControllerClockState* state = token;
    oserr_t                        status;

    // An ended controller answers OS_ENOTCONNECTED from the request layer.
    usched_mtx_lock(&node->Controller->OperationLock);
    status = DmControllerClockGetRate(node->Controller, state->Clock, rate);
    usched_mtx_unlock(&node->Controller->OperationLock);
    if (status != OS_EOK) {
        return DmOwnerDriverResult(status);
    }
    return OS_EOK;
}

static oserr_t
__ClockSetMinRate(
    _In_  void*     context,
    _In_  void*     token,
    _In_  uint64_t  minimum,
    _Out_ uint64_t* rate)
{
    struct DmControllerClockNode*  node = context;
    struct DmControllerClockState* state = token;
    oserr_t                        status;

    // An ended controller answers OS_ENOTCONNECTED from the request layer.
    // The driver's OS_ENOTSUPPORTED is a failed request, as for the rate read.
    usched_mtx_lock(&node->Controller->OperationLock);
    status = DmControllerClockSetMinRate(node->Controller, state->Clock, minimum, rate);
    usched_mtx_unlock(&node->Controller->OperationLock);
    if (status != OS_EOK) {
        return DmOwnerDriverResult(status);
    }
    return OS_EOK;
}

static const struct DmDependencyOperations g_controllerClockOperations = {
    .Acquire = __ClockAcquire,
    .Release = __ClockRelease,
    .Accepts = __ClockAccepts,
    .ClockRate = __ClockRate,
    .ClockSetMinRate = __ClockSetMinRate
};

oserr_t
DmControllerClocksRegister(
    _In_ struct DmController*             controller,
    _In_ const struct FdtControllerNodes* nodes)
{
    oserr_t status;
    oserr_t undoStatus;

    // The clock node first, then one owner per manifest route. Every
    // node gets its own registration, because consumers name them separately.
    if (nodes->ClockNode != FDT_CONTROLLER_NONE) {
        controller->ClockNodes[controller->ClockNodeCount++] = (struct DmControllerClockNode) {
            .Controller = controller,
            .Node = nodes->ClockNode
        };
    }

    for (uint32_t i = 0; i < nodes->RouteCount; i++) {
        controller->ClockNodes[controller->ClockNodeCount++] = (struct DmControllerClockNode) {
            .Controller = controller,
            .Node = nodes->Routes[i].Node,
            .Routed = 1,
            .SourceClock = nodes->Routes[i].SourceClock,
            .ControllerClock = nodes->Routes[i].ControllerClock
        };
    }

    for (uint32_t i = 0; i < controller->ClockNodeCount; i++) {
        status = DmDependencyRegister(
            controller->ClockNodes[i].Node,
            FdtPlatformClock,
            &g_controllerClockOperations,
            &controller->ClockNodes[i]
        );
        if (status != OS_EOK) {
            ERROR("DmControllerClocksRegister: clock node %u could not be registered (%u)",
                  controller->ClockNodes[i].Node, status);
            // Undo the registrations made so far. They have no users yet.
            // The caller gets the registration error either way. A node
            // that stays registered stays in ClockNodes, see
            // DmControllerClocksUnregister.
            controller->ClockNodeCount = i;
            undoStatus = DmControllerClocksUnregister(controller);
            if (undoStatus != OS_EOK) {
                ERROR("DmControllerClocksRegister: %u clock nodes could not be unregistered again (%u)",
                      controller->ClockNodeCount, undoStatus);
            }
            return status;
        }
    }
    return OS_EOK;
}

oserr_t
DmControllerClocksUnregister(
    _In_ struct DmController* controller)
{
    uint32_t node;
    uint32_t users;
    oserr_t  status;

    // Check every node before changing anything, so a refused call leaves
    // every registration as it was. A registration points into the
    // controller record, so a node that still has users must keep both.
    // A driver that disables its clock controller too early ends up here,
    // which is why this is a warning.
    for (uint32_t i = 0; i < controller->ClockNodeCount; i++) {
        node = controller->ClockNodes[i].Node;
        users = DmDependencyUsers(node, FdtPlatformClock);
        if (users != 0) {
            WARNING("DmControllerClocksUnregister: clock node %u still has %u users (%u)",
                    node, users, OS_EBUSY);
            return OS_EBUSY;
        }
    }

    // Unregister from the last node down and shorten the list with each
    // one. ClockNodes then always names exactly the nodes that are still
    // registered, also when a node fails.
    while (controller->ClockNodeCount != 0) {
        node = controller->ClockNodes[controller->ClockNodeCount - 1].Node;
        status = DmDependencyUnregister(node, FdtPlatformClock);
        if (status != OS_EOK && status != OS_ENOENT) {
            ERROR("DmControllerClocksUnregister: clock node %u could not be unregistered (%u)",
                  node, status);
            return status;
        }

        // OS_ENOENT means the node has no registration. Nothing points
        // into the record for it, so it leaves the list as well.
        if (status == OS_ENOENT) {
            WARNING("DmControllerClocksUnregister: clock node %u was not registered", node);
        }
        controller->ClockNodeCount--;
    }
    return OS_EOK;
}
