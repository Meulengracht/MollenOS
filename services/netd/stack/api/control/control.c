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
 *
 * The control module. See control.h and control-module.h.
 */

#include "control-module.h"
#include <ddk/utils.h>
#include <stdlib.h>
#include <string.h>

// The only kind of timer event of the module. The user tells its timers apart
// by their target.
#define __TIMER_USER 0

/**
 * @brief Where the module is in its life. It starts without a user, moves to
 * NET_CONTROL_STATE_RUNNING when the hooks are set, and moves permanently to
 * NET_CONTROL_STATE_QUIESCED when the shutdown of the stack starts. Hooks
 * only run in NET_CONTROL_STATE_RUNNING.
 */
enum NetControlState {
    NET_CONTROL_STATE_NO_USER = 0,
    NET_CONTROL_STATE_RUNNING,
    NET_CONTROL_STATE_QUIESCED
};

struct NetControl {
    NetModuleServices_t  Services;
    // The number the stack gave the module, for its timer events.
    uint32_t             Module;
    enum NetControlState State;
    NetControlHooks_t    Hooks;
};

/**
 * The module.
 */

// See NetModule_t.OnInterfaceEvent.
static void
__OnInterfaceEvent(
    _In_ void*                      context,
    _In_ uint64_t                   now,
    _In_ const NetInterfaceEvent_t* event)
{
    NetControl_t* control = context;

    if (control->State != NET_CONTROL_STATE_RUNNING || control->Hooks.OnInterfaceEvent == NULL) {
        return;
    }
    control->Hooks.OnInterfaceEvent(control->Hooks.Context, now, event);
}

// See NetModule_t.OnTimer.
static void
__OnTimer(
    _In_ void*                  context,
    _In_ uint64_t               now,
    _In_ const NetTimerEvent_t* event)
{
    NetControl_t* control = context;

    if (control->State != NET_CONTROL_STATE_RUNNING || control->Hooks.OnTimer == NULL) {
        return;
    }
    if (event->Kind != __TIMER_USER) {
        ERROR("NET-CONTROL: a timer of unknown kind %u expired", event->Kind);
        return;
    }
    control->Hooks.OnTimer(control->Hooks.Context, now, event->TargetId, event->TargetGeneration);
}

// Gives the user its last call. See NetModule_t.Quiesce.
static void
__Quiesce(
    _In_ void* context)
{
    NetControl_t*        control = context;
    enum NetControlState previous = control->State;

    control->State = NET_CONTROL_STATE_QUIESCED;
    if (previous != NET_CONTROL_STATE_RUNNING || control->Hooks.Quiesce == NULL) {
        return;
    }
    control->Hooks.Quiesce(control->Hooks.Context);
}

static void
__Destroy(
    _In_ void* context)
{
    free(context);
}

oserr_t
NetControlAdd(
    _In_  const NetModuleServices_t* services,
    _Out_ NetControl_t**             controlOut)
{
    NetModule_t   module;
    NetControl_t* control;
    oserr_t       oserr;

    if (services == NULL || controlOut == NULL || services->Interfaces == NULL ||
        services->Addresses == NULL || services->Routes == NULL || services->Timers == NULL ||
        services->Random == NULL) {
        return OS_EINVALPARAMS;
    }

    control = calloc(1, sizeof(NetControl_t));
    if (control == NULL) {
        ERROR("NET-CONTROL: failed to allocate the control module");
        return OS_EOOM;
    }
    control->Services = *services;
    control->State = NET_CONTROL_STATE_NO_USER;

    // The module receives no frames and holds nothing, so it is always idle.
    memset(&module, 0, sizeof(module));
    module.Name = "control";
    module.Context = control;
    module.OnTimer = __OnTimer;
    module.OnInterfaceEvent = __OnInterfaceEvent;
    module.Quiesce = __Quiesce;
    module.Destroy = __Destroy;
    oserr = services->AddModule(services->CoreContext, &module, &control->Module);
    if (oserr != OS_EOK) {
        // A refused module was not touched by the stack, so it is freed here.
        ERROR("NET-CONTROL: adding the control module to the stack failed: %u", oserr);
        __Destroy(control);
        return oserr;
    }
    *controlOut = control;
    return OS_EOK;
}

oserr_t
NetControlSetHooks(
    _In_ NetControl_t*            control,
    _In_ const NetControlHooks_t* hooks)
{
    if (control == NULL || hooks == NULL) {
        return OS_EINVALPARAMS;
    }
    if (control->State == NET_CONTROL_STATE_RUNNING) {
        return OS_EEXISTS;
    }
    if (control->State == NET_CONTROL_STATE_QUIESCED) {
        return OS_ENOTCONNECTED;
    }
    control->Hooks = *hooks;
    control->State = NET_CONTROL_STATE_RUNNING;
    return OS_EOK;
}

/**
 * Interfaces, addresses and routes.
 */

uint32_t
NetControlGetInterfaceCapacity(
    _In_ NetControl_t* control)
{
    if (control == NULL) {
        return 0;
    }
    return NetInterfaceTableGetCapacity(control->Services.Interfaces);
}

oserr_t
NetControlGetInterface(
    _In_  NetControl_t*            control,
    _In_  const NetInterfaceRef_t* interfaceRef,
    _Out_ NetInterface_t*          interfaceOut)
{
    if (control == NULL || interfaceRef == NULL || interfaceOut == NULL) {
        return OS_EINVALPARAMS;
    }
    return NetInterfaceTableGet(control->Services.Interfaces, interfaceRef, interfaceOut);
}

oserr_t
NetControlSetAdminState(
    _In_ NetControl_t*            control,
    _In_ const NetInterfaceRef_t* interfaceRef,
    _In_ bool                     adminUp)
{
    if (control == NULL || interfaceRef == NULL) {
        return OS_EINVALPARAMS;
    }
    return NetInterfaceTableSetAdminState(control->Services.Interfaces, interfaceRef, adminUp);
}

oserr_t
NetControlAddAddress(
    _In_  NetControl_t*                control,
    _In_  const NetInterfaceAddress_t* address,
    _Out_ NetAddressRef_t*             addressRefOut)
{
    if (control == NULL || address == NULL || addressRefOut == NULL) {
        return OS_EINVALPARAMS;
    }
    return NetAddressTableAdd(control->Services.Addresses, address, addressRefOut);
}

oserr_t
NetControlRemoveAddress(
    _In_ NetControl_t*          control,
    _In_ const NetAddressRef_t* addressRef)
{
    if (control == NULL || addressRef == NULL) {
        return OS_EINVALPARAMS;
    }
    return NetAddressTableRemove(control->Services.Addresses, addressRef);
}

oserr_t
NetControlSetAddressLifetimes(
    _In_ NetControl_t*          control,
    _In_ const NetAddressRef_t* addressRef,
    _In_ uint64_t               preferredUntil,
    _In_ uint64_t               validUntil)
{
    if (control == NULL || addressRef == NULL) {
        return OS_EINVALPARAMS;
    }
    return NetAddressTableSetLifetimes(control->Services.Addresses, addressRef, preferredUntil, validUntil);
}

oserr_t
NetControlAddRoute(
    _In_ NetControl_t*     control,
    _In_ const NetRoute_t* route)
{
    if (control == NULL || route == NULL) {
        return OS_EINVALPARAMS;
    }
    return NetRouteTableAdd(control->Services.Routes, route);
}

oserr_t
NetControlRemoveRoute(
    _In_ NetControl_t*     control,
    _In_ const NetRoute_t* route)
{
    if (control == NULL || route == NULL) {
        return OS_EINVALPARAMS;
    }
    return NetRouteTableRemove(control->Services.Routes, route);
}

/**
 * Timers and random numbers.
 */

oserr_t
NetControlStartTimer(
    _In_  NetControl_t*  control,
    _In_  uint64_t       deadline,
    _In_  uint64_t       targetId,
    _In_  uint64_t       targetGeneration,
    _Out_ NetTimerRef_t* timerOut)
{
    NetTimerEvent_t event;

    if (control == NULL || timerOut == NULL) {
        return OS_EINVALPARAMS;
    }
    if (control->State == NET_CONTROL_STATE_QUIESCED) {
        return OS_ENOTCONNECTED;
    }

    event.Module = control->Module;
    event.Kind = __TIMER_USER;
    event.TargetId = targetId;
    event.TargetGeneration = targetGeneration;
    return NetTimerSchedule(control->Services.Timers, deadline, &event, timerOut);
}

oserr_t
NetControlCancelTimer(
    _In_ NetControl_t*        control,
    _In_ const NetTimerRef_t* timer)
{
    if (control == NULL || timer == NULL) {
        return OS_EINVALPARAMS;
    }
    return NetTimerCancel(control->Services.Timers, timer);
}

uint32_t
NetControlRandom(
    _In_ NetControl_t* control)
{
    if (control == NULL) {
        return 0;
    }
    return control->Services.Random(control->Services.CoreContext);
}
