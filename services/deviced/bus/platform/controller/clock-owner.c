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
 * deviced started is stopped again when its last user is gone.
 *
 * Everything here runs with the platform bus lock held.
 */

#include <ddk/utils.h>

#include <bus/platform/records.h>
#include <bus/platform/controller/record.h>
#include <bus/platform/owners/owner-list.h>

// Result of a clock request, as the clock owner passes it on. A driver reads
// OS_ENOTSUPPORTED from DeviceClockGetRate as "the owner cannot report a
// rate", and deviced uses it in DevicePrepare for a dependency without an
// owner. A clock controller driver that fails a request with that code has
// failed, so it becomes OS_EDEVFAULT. Every other code is passed on.
static oserr_t
__ClockChecked(
    _In_ struct PlatformController* controller,
    _In_ oserr_t                    status)
{
    status = PlatformControllerCheckResult(controller, status);
    return status == OS_ENOTSUPPORTED ? OS_EDEVFAULT : status;
}

static struct PlatformControllerClockState*
__ClockState(
    _In_ struct PlatformController* controller,
    _In_ uint32_t                   clock)
{
    struct PlatformControllerClockState* unused = NULL;

    for (uint32_t i = 0; i < PLATFORM_CONTROLLER_MAX_CLOCKS; i++) {
        struct PlatformControllerClockState* state = &controller->Clocks[i];

        if (state->State != PlatformControllerClockFree && state->Clock == clock) {
            return state;
        }
        if (state->State == PlatformControllerClockFree && unused == NULL) {
            unused = state;
        }
    }

    // Taking a free slot here is harmless, because a failed first acquire
    // leaves the slot free again.
    if (unused != NULL) {
        unused->Clock = clock;
        unused->State = PlatformControllerClockFree;
    }
    return unused;
}

static int
__ClockAccepts(
    _In_ void*                               context,
    _In_ const struct FdtPlatformDependency* dependency)
{
    struct PlatformControllerClockNode* node = context;

    if (node->Controller->State == PlatformControllerEnded || dependency->ArgumentCount != 1) {
        return 0;
    }

    // A routed node handles only the clock its manifest route names.
    if (node->Routed) {
        return dependency->Arguments[0] == node->SourceClock;
    }
    return 1;
}

static oserr_t
__ClockAcquire(
    _In_  void*                               context,
    _In_  const struct FdtPlatformDependency* dependency,
    _Out_ void**                              token)
{
    struct PlatformControllerClockNode*  node = context;
    struct PlatformController*           controller = node->Controller;
    struct PlatformControllerClockState* state;
    uint32_t                             clock;
    int                                  enabled;
    oserr_t                              status;

    if (controller->State == PlatformControllerEnded) {
        return OS_ENOTCONNECTED;
    }

    if (!__ClockAccepts(context, dependency)) {
        ERROR("__ClockAcquire: clock node %u does not handle this clock", node->Node);
        return OS_ENOTSUPPORTED;
    }

    clock = node->Routed ? node->ControllerClock : dependency->Arguments[0];
    state = __ClockState(controller, clock);
    if (state == NULL) {
        ERROR("__ClockAcquire: clock node %u has more than %u clocks in use",
              node->Node, (uint32_t)PLATFORM_CONTROLLER_MAX_CLOCKS);
        return OS_ENOTSUPPORTED;
    }

    if (state->Users == UINT32_MAX) {
        ERROR("__ClockAcquire: clock node %u clock %u has too many users", node->Node, clock);
        return OS_EOVERFLOW;
    }

    // Only the first user looks at the clock. Later users share its state.
    // The slot leaves PlatformControllerClockFree only once nothing can fail.
    if (state->State == PlatformControllerClockFree) {
        status = __ClockChecked(
            controller,
            PlatformControllerClockGetEnabled(&controller->Target, clock, &enabled)
        );
        if (status != OS_EOK) {
            ERROR("__ClockAcquire: clock %u state could not be read (%u)", clock, status);
            return status;
        }

        if (!enabled) {
            status = __ClockChecked(
                controller,
                PlatformControllerClockSetEnabled(&controller->Target, clock, 1)
            );
            if (status != OS_EOK) {
                ERROR("__ClockAcquire: clock %u could not be started (%u)", clock, status);
                return status;
            }
            state->State = PlatformControllerClockStarted;
        } else {
            state->State = PlatformControllerClockFoundRunning;
        }
    }

    state->Users++;
    *token = state;
    return OS_EOK;
}

static oserr_t
__ClockRelease(
    _In_ void* context,
    _In_ void* token)
{
    struct PlatformControllerClockNode*  node = context;
    struct PlatformController*           controller = node->Controller;
    struct PlatformControllerClockState* state = token;
    oserr_t                              status;

    // Leave the clock as the first user found it. A clock that was running
    // before deviced touched it keeps running.
    if (state->Users == 1 && state->State == PlatformControllerClockStarted &&
        controller->State == PlatformControllerWorking) {
        status = PlatformControllerCheckResult(
            controller,
            PlatformControllerClockSetEnabled(&controller->Target, state->Clock, 0)
        );

        // A gone driver cannot stop the clock any more. Finish the release so
        // the consumer can stop. Other errors keep the token for a retry.
        if (status != OS_EOK && controller->State == PlatformControllerWorking) {
            ERROR("__ClockRelease: clock %u could not be stopped (%u)", state->Clock, status);
            return status;
        }
    }

    state->Users--;
    if (state->Users == 0) {
        state->State = PlatformControllerClockFree;
    }
    return OS_EOK;
}

static oserr_t
__ClockRate(
    _In_  void*     context,
    _In_  void*     token,
    _Out_ uint64_t* rate)
{
    struct PlatformControllerClockNode*  node = context;
    struct PlatformControllerClockState* state = token;

    if (node->Controller->State == PlatformControllerEnded) {
        return OS_ENOTCONNECTED;
    }
    return __ClockChecked(
        node->Controller,
        PlatformControllerClockGetRate(&node->Controller->Target, state->Clock, rate)
    );
}

static const struct PlatformDependencyOperations g_controllerClockOperations = {
    .Acquire = __ClockAcquire,
    .Release = __ClockRelease,
    .Accepts = __ClockAccepts,
    .ClockRate = __ClockRate
};

oserr_t
PlatformControllerClocksRegister(
    _In_ struct PlatformController*       controller,
    _In_ const struct FdtControllerNodes* nodes)
{
    struct PlatformBus* bus = controller->Entry->Bus;
    oserr_t             status;
    oserr_t             undoStatus;

    // The clock node first, then one owner per manifest route. Every
    // node gets its own registration, because consumers name them separately.
    if (nodes->ClockNode != FDT_CONTROLLER_NONE) {
        controller->ClockNodes[controller->ClockNodeCount++] = (struct PlatformControllerClockNode) {
            .Controller = controller,
            .Node = nodes->ClockNode
        };
    }

    for (uint32_t i = 0; i < nodes->RouteCount; i++) {
        controller->ClockNodes[controller->ClockNodeCount++] = (struct PlatformControllerClockNode) {
            .Controller = controller,
            .Node = nodes->Routes[i].Node,
            .Routed = 1,
            .SourceClock = nodes->Routes[i].SourceClock,
            .ControllerClock = nodes->Routes[i].ControllerClock
        };
    }

    for (uint32_t i = 0; i < controller->ClockNodeCount; i++) {
        status = PlatformDependencyRegisterLocked(
            bus,
            controller->ClockNodes[i].Node,
            &g_controllerClockOperations,
            &controller->ClockNodes[i]
        );
        if (status != OS_EOK) {
            ERROR("PlatformControllerClocksRegister: clock node %u could not be registered (%u)",
                  controller->ClockNodes[i].Node, status);
            // Undo the registrations made so far. They have no users yet.
            // The caller gets the registration error either way. A node
            // that stays registered stays in ClockNodes, see
            // PlatformControllerClocksUnregister.
            controller->ClockNodeCount = i;
            undoStatus = PlatformControllerClocksUnregister(controller);
            if (undoStatus != OS_EOK) {
                ERROR("PlatformControllerClocksRegister: %u clock nodes could not be unregistered again (%u)",
                      controller->ClockNodeCount, undoStatus);
            }
            return status;
        }
    }
    return OS_EOK;
}

oserr_t
PlatformControllerClocksUnregister(
    _In_ struct PlatformController* controller)
{
    struct PlatformBus* bus = controller->Entry->Bus;
    uint32_t            node;
    uint32_t            users;
    oserr_t             status;

    // Check every node before changing anything, so a refused call leaves
    // every registration as it was. A registration points into the
    // controller record, so a node that still has users must keep both.
    // A driver that disables its clock controller too early ends up here,
    // which is why this is a warning.
    for (uint32_t i = 0; i < controller->ClockNodeCount; i++) {
        node = controller->ClockNodes[i].Node;
        users = PlatformDependencyUsers(bus, node);
        if (users != 0) {
            WARNING("PlatformControllerClocksUnregister: clock node %u still has %u users (%u)",
                    node, users, OS_EBUSY);
            return OS_EBUSY;
        }
    }

    // Unregister from the last node down and shorten the list with each
    // one. ClockNodes then always names exactly the nodes that are still
    // registered, also when a node fails.
    while (controller->ClockNodeCount != 0) {
        node = controller->ClockNodes[controller->ClockNodeCount - 1].Node;
        status = PlatformDependencyUnregisterLocked(bus, node);
        if (status != OS_EOK && status != OS_ENOENT) {
            ERROR("PlatformControllerClocksUnregister: clock node %u could not be unregistered (%u)",
                  node, status);
            return status;
        }

        // OS_ENOENT means the node has no registration. Nothing points
        // into the record for it, so it leaves the list as well.
        if (status == OS_ENOENT) {
            WARNING("PlatformControllerClocksUnregister: clock node %u was not registered", node);
        }
        controller->ClockNodeCount--;
    }
    return OS_EOK;
}
