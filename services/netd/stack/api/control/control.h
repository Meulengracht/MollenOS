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
 * Interface configuration on the stack worker: the interface for the part of
 * netd that configures interfaces, such as a DHCP client.
 *
 * The stack keeps the interface, address and route tables, and only its
 * worker writes them. The user of this header runs on that worker too. It has
 * two parts:
 *
 *   NetControlHooks_t  what the stack calls on the user
 *   NetControl*        what the user may call on the stack
 *
 * The stack calls a hook when an interface changes, when a timer of the user
 * expires, and once when the shutdown of the stack starts (Quiesce). The
 * first two get the time of the work item they run for, so the user never
 * reads a clock. No hook runs after Quiesce. The control module has one user,
 * which sets the hooks before the worker starts.
 *
 * The functions read an interface, set its administrative state, add and
 * remove addresses and routes, start and cancel timers, and give random
 * numbers. Each one is a direct call into a table or the timer queue of the
 * stack. Only the stack worker may call them, which means from inside a hook
 * or before the worker starts. Other threads use the commands of the stack
 * (core/command.h), which end in the same table functions.
 *
 * The user gets no NetModuleServices_t: it cannot receive frames, send link
 * frames or add modules. It sends and receives datagrams through UDP
 * (udp/udp.h). The runtime adds the module with NetControlAdd
 * (control-module.h). docs/configuration-design.md describes the design.
 */

#ifndef __NETD_CONTROL_CONTROL_H__
#define __NETD_CONTROL_CONTROL_H__

#include "../../core/module.h"

typedef struct NetControl NetControl_t;

/**
 * @brief What the control module calls on its user. All hooks run on the stack
 * worker and must not block. A hook that the user does not need is left NULL.
 */
typedef struct NetControlHooks {
    // Passed to every hook.
    void* Context;
    // Called at once when an interface changes. See enum NetInterfaceEventKind
    // for the kinds and what the entry of the event holds.
    void  (*OnInterfaceEvent)(void* context, uint64_t now, const NetInterfaceEvent_t* event);
    // Called when a timer of NetControlStartTimer expires, with the target the
    // user gave it. The timer queue has removed the timer before the hook
    // runs, so the hook may start a new one at once. The user must check that
    // the target still exists, since it may have gone while the timer waited.
    void  (*OnTimer)(void* context, uint64_t now, uint64_t targetId, uint64_t targetGeneration);
    // Called once, when the shutdown of the stack starts. The user must cancel
    // its timers and close its UDP sockets here. UDP is quiesced already, so
    // it takes no new socket, but it still closes the open ones.
    void  (*Quiesce)(void* context);
} NetControlHooks_t;

/**
 * @brief Sets the hooks of the user. Call it once, before the worker starts.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument, OS_EEXISTS if the
 *         module has hooks already, or OS_ENOTCONNECTED if the stack is
 *         shutting down.
 */
__EXTERN oserr_t
NetControlSetHooks(
    _In_ NetControl_t*            control,
    _In_ const NetControlHooks_t* hooks);

/**
 * @return The number of interface slots of the stack, or 0 if control is
 *         NULL. The slot of every interface reference (NetInterfaceRef_t.Slot)
 *         is below it.
 */
__EXTERN uint32_t
NetControlGetInterfaceCapacity(
    _In_ NetControl_t* control);

/**
 * @brief Copies the entry of an interface.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument, or OS_ENOENT if the
 *         reference is stale.
 */
__EXTERN oserr_t
NetControlGetInterface(
    _In_  NetControl_t*            control,
    _In_  const NetInterfaceRef_t* interfaceRef,
    _Out_ NetInterface_t*          interfaceOut);

/**
 * @brief Sets an interface administratively up or down. Frames only move
 * through an interface that is up.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument, or OS_ENOENT if the
 *         reference is stale.
 */
__EXTERN oserr_t
NetControlSetAdminState(
    _In_ NetControl_t*            control,
    _In_ const NetInterfaceRef_t* interfaceRef,
    _In_ bool                     adminUp);

/**
 * @brief Adds an address to the interface that address->Interface names.
 *
 * @return OS_EINVALPARAMS for a missing argument, or the status of
 *         NetAddressTableAdd (tables/address.h).
 */
__EXTERN oserr_t
NetControlAddAddress(
    _In_  NetControl_t*                control,
    _In_  const NetInterfaceAddress_t* address,
    _Out_ NetAddressRef_t*             addressRefOut);

/**
 * @brief Removes an address that NetControlAddAddress added.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument, or OS_ENOENT if the
 *         reference is stale.
 */
__EXTERN oserr_t
NetControlRemoveAddress(
    _In_ NetControl_t*          control,
    _In_ const NetAddressRef_t* addressRef);

/**
 * @brief Changes when an address stops being preferred and when it stops being
 * valid. Both are times of the stack clock in nanoseconds.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument or if the preferred
 *         lifetime ends after the valid one, or OS_ENOENT if the reference is
 *         stale.
 */
__EXTERN oserr_t
NetControlSetAddressLifetimes(
    _In_ NetControl_t*          control,
    _In_ const NetAddressRef_t* addressRef,
    _In_ uint64_t               preferredUntil,
    _In_ uint64_t               validUntil);

/**
 * @brief Adds a route on the interface that route->Interface names.
 *
 * @return OS_EINVALPARAMS for a missing argument, or the status of
 *         NetRouteTableAdd (tables/route.h).
 */
__EXTERN oserr_t
NetControlAddRoute(
    _In_ NetControl_t*     control,
    _In_ const NetRoute_t* route);

/**
 * @brief Removes the route that has the same destination, prefix, interface
 * and metric as route.
 *
 * @return OS_EINVALPARAMS for a missing argument, or the status of
 *         NetRouteTableRemove (tables/route.h).
 */
__EXTERN oserr_t
NetControlRemoveRoute(
    _In_ NetControl_t*     control,
    _In_ const NetRoute_t* route);

/**
 * @brief Starts a timer of the user in the timer queue of the stack. When it
 * expires, the OnTimer hook gets targetId and targetGeneration back.
 *
 * @param deadline Time of the stack clock in nanoseconds. NET_TIME_NONE is not
 *                 allowed.
 * @param timerOut Receives the timer, for NetControlCancelTimer.
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument, OS_ENOTCONNECTED if
 *         the stack is shutting down, or the status of NetTimerSchedule
 *         (util/timer.h), such as OS_EBUSY when the queue is full.
 */
__EXTERN oserr_t
NetControlStartTimer(
    _In_  NetControl_t*  control,
    _In_  uint64_t       deadline,
    _In_  uint64_t       targetId,
    _In_  uint64_t       targetGeneration,
    _Out_ NetTimerRef_t* timerOut);

/**
 * @brief Cancels a timer that NetControlStartTimer started.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument, or the status of
 *         NetTimerCancel (util/timer.h) for a timer that is not pending.
 */
__EXTERN oserr_t
NetControlCancelTimer(
    _In_ NetControl_t*        control,
    _In_ const NetTimerRef_t* timer);

/**
 * @return A 32-bit random value from the random callback of the stack, or 0
 *         if the stack configuration supplied none.
 */
__EXTERN uint32_t
NetControlRandom(
    _In_ NetControl_t* control);

#endif //!__NETD_CONTROL_CONTROL_H__
