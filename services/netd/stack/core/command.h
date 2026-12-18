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
 * Worker commands: the only way for other threads to change stack state.
 *
 * Interface, route and timer state belongs to the stack worker. Configuration
 * code runs on other threads, so it describes what it wants as a command and
 * submits it. Socket operations use operations/operation.h instead. The worker
 * takes the commands in order, runs them between packet handlers, and reports
 * the result to the completion function of the command, on the worker thread.
 *
 * This header holds the commands themselves. The queue that carries them to
 * the worker is in command-queue.h, which only the stack includes.
 */

#ifndef __NETD_CORE_COMMAND_H__
#define __NETD_CORE_COMMAND_H__

#include "../routing/tables/address.h"
#include "../routing/tables/route.h"

struct NetCore;

enum NetCommandType {
    NET_COMMAND_NONE = 0,
    // Change the administrative state of a logical interface.
    NET_COMMAND_SET_ADMIN_STATE,
    // Add or remove a static route on a logical interface.
    NET_COMMAND_ROUTE_ADD,
    NET_COMMAND_ROUTE_REMOVE,
    // Add or remove an address of a logical interface.
    NET_COMMAND_ADDRESS_ADD,
    NET_COMMAND_ADDRESS_REMOVE,
    // Remove a logical interface, its routes and its addresses. It fails with
    // OS_EBUSY while an adapter is attached, because the interface outlives
    // driver replacement.
    NET_COMMAND_REMOVE_INTERFACE,
    // Run a function on the worker and report when it returns. This is for
    // short work that needs worker state. A socket operation that outlives the
    // call (connect, send, receive) is not a command. It is an operation of the
    // operation engine (operations/operation.h), which keeps its socket alive,
    // charges its resources and reports its own completion.
    NET_COMMAND_CALL
};

typedef struct NetCommand NetCommand_t;

/**
 * @brief Reports the result of a command. It runs on the worker thread, so it
 * must not block. It may submit new commands.
 */
typedef void (*NetCommandCompletion_t)(
    _In_ void*               context,
    _In_ const NetCommand_t* command,
    _In_ oserr_t             status);

/**
 * @brief A function that runs on the worker for NET_COMMAND_CALL.
 */
typedef oserr_t (*NetCommandFunction_t)(
    _In_ struct NetCore* core,
    _In_ void*           context);

/**
 * @brief One command, copied into the queue by value. Device and Port name the
 * logical interface the command is for, which stays the same when its driver is
 * replaced. A nonzero InstanceId requires that adapter instance to be attached
 * when the command runs, so a command prepared for a driver that has since been
 * replaced fails with OS_ENOENT. A zero InstanceId accepts any adapter, or none.
 *
 * For addresses, Address.Interface is ignored in the same way, and a removal
 * matches the address bytes and zone only.
 *
 * For routes, Route.Interface is ignored. The worker fills it in from the
 * device and port, because other threads do not hold interface references.
 * Cookie is returned untouched to the completion function.
 */
struct NetCommand {
    enum NetCommandType    Type;
    uuid_t                 Device;
    uint32_t               Port;
    uint64_t               InstanceId;
    bool                   AdminUp;
    NetRoute_t             Route;
    NetInterfaceAddress_t  Address;
    NetCommandFunction_t   Function;
    void*                  FunctionContext;
    NetCommandCompletion_t Completion;
    void*                  CompletionContext;
    uint64_t               Cookie;
};

#endif //!__NETD_CORE_COMMAND_H__
