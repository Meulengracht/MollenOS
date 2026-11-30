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
 * Handlers of the worker commands (see command.h). Other threads describe a
 * change as a command, and the worker runs it here, between packet handlers.
 * This is the command work source of the pass (see pass.c). It takes one
 * command from the queue, runs its handler and reports the status to the
 * completion function of the command.
 *
 * A handler returns the status that the submitter gets. A refused command is a
 * normal answer to the submitter, so the handlers do not log it. The worker
 * traces the status of every command that failed.
 */

#include "core-private.h"
#include <ddk/utils.h>

// Adds or removes a static route. The command carries no interface reference,
// since other threads do not hold one, so it is filled in here.
static oserr_t
__RunRouteCommand(
    _In_ NetCore_t*            core,
    _In_ const NetCommand_t*   command,
    _In_ const NetInterface_t* entry)
{
    NetRoute_t route;

    route = command->Route;
    route.Interface = entry->Self;
    if (command->Type == NET_COMMAND_ROUTE_ADD) {
        return NetRouteTableAdd(core->Routes, &route);
    }
    return NetRouteTableRemove(core->Routes, &route);
}

// Adds an address to the interface of the command.
static oserr_t
__RunAddressAdd(
    _In_ NetCore_t*            core,
    _In_ const NetCommand_t*   command,
    _In_ const NetInterface_t* entry)
{
    NetInterfaceAddress_t address;
    NetAddressRef_t       addressRef;

    address = command->Address;
    address.Interface = entry->Self;
    return NetAddressTableAdd(core->Addresses, &address, &addressRef);
}

// Removes an address. It is matched by its bytes and zone, and must belong to
// the interface of the command.
static oserr_t
__RunAddressRemove(
    _In_ NetCore_t*            core,
    _In_ const NetCommand_t*   command,
    _In_ const NetInterface_t* entry)
{
    NetInterfaceAddress_t address;
    NetAddressEntry_t     found;
    oserr_t               oserr;

    // The zone of a link scope address is the zone of the interface.
    address = command->Address;
    if (NetAddressNeedsZone(&address.Address) && address.Address.ZoneId == 0) {
        address.Address.ZoneId = entry->ZoneId;
    }

    oserr = NetAddressTableFindLocal(core->Addresses, &address.Address, &found);
    if (oserr != OS_EOK) {
        return oserr;
    }
    if (!NetInterfaceRefEquals(&found.Value.Interface, &entry->Self)) {
        return OS_ENOENT;
    }
    return NetAddressTableRemove(core->Addresses, &found.Self);
}

// Runs one worker command and returns the status that is reported to its
// completion function.
static oserr_t
__ExecuteCommand(
    _In_ NetCore_t*          core,
    _In_ const NetCommand_t* command)
{
    NetInterface_t entry;
    oserr_t        oserr;

    // A call names no interface. Every other command is for the interface of
    // its device and port, which must exist.
    if (command->Type == NET_COMMAND_CALL) {
        return command->Function(core, command->FunctionContext);
    }

    oserr = NetCoreFindInterface(core, command->Device, command->Port, command->InstanceId, &entry);
    if (oserr != OS_EOK) {
        return oserr;
    }

    switch (command->Type) {
        case NET_COMMAND_SET_ADMIN_STATE:
            return NetInterfaceTableSetAdminState(core->Interfaces, &entry.Self, command->AdminUp);
        case NET_COMMAND_ROUTE_ADD:
        case NET_COMMAND_ROUTE_REMOVE:
            return __RunRouteCommand(core, command, &entry);
        case NET_COMMAND_ADDRESS_ADD:
            return __RunAddressAdd(core, command, &entry);
        case NET_COMMAND_ADDRESS_REMOVE:
            return __RunAddressRemove(core, command, &entry);
        case NET_COMMAND_REMOVE_INTERFACE:
            return NetCoreRemoveInterface(core, &entry);
        default:
            return OS_EINVALPARAMS;
    }
}

// Tells if another thread has published a command.
static bool
__CommandHasWork(
    _In_ void*    context,
    _In_ uint64_t now)
{
    NetCore_t* core = context;
    return NetCommandQueueHasPending(&core->Commands);
}

// Takes one command, runs it and reports its status.
static void
__CommandRunOne(
    _In_ void*    context,
    _In_ uint64_t now)
{
    NetCore_t*   core = context;
    NetCommand_t command;
    oserr_t      status;

    if (NetCommandQueueTake(&core->Commands, &command) != OS_EOK) {
        return;
    }

    status = __ExecuteCommand(core, &command);
    if (status != OS_EOK) {
        TRACE("NET-CORE: command %u failed: %u", command.Type, status);
    }
    // The completion runs after the change, on the worker, so the submitter
    // sees the new state when it is told.
    if (command.Completion != NULL) {
        command.Completion(command.CompletionContext, &command, status);
    }
}

void
NetCoreGetCommandSource(
    _In_  NetCore_t*            core,
    _Out_ NetSchedulerSource_t* sourceOut)
{
    *sourceOut = (NetSchedulerSource_t) {
        .Context = core,
        .HasWork = __CommandHasWork,
        .RunOne = __CommandRunOne
    };
}
