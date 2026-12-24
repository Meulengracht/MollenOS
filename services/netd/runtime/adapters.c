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
 * What connects the stack to the adapter registry. The stack knows nothing of the
 * registry, and the registry nothing of the stack.
 *
 * The backend of the bridge (NetBridgeBackend_t) sends the calls of the stack to
 * the registry. The operations of the table take a context and the
 * NetworkAdapterRegistry* functions have none, so each operation below drops it
 * and calls the registry.
 *
 * The adapter work source (NetCoreConfig_t.Adapters) reads the messages of the
 * drivers, one per item. The requests that follow are sent at the end of the pass
 * (see worker.c).
 */

#include "runtime-private.h"
#include "../adapters/registry/registry.h"

// Free places the list of waiting frames must have before a driver message is read.
// NET_ADAPTER_BATCH_MAX is the most frames one message can report. The one more is
// for the frame that the stack took last. It is no longer in the list, but its
// record is not free yet: the source that returns records runs before the one that
// takes frames, so the record comes back a round later, after the next message was
// read. Each round takes one frame and returns one, so there is never more than one
// such record.
#define __MESSAGE_ROOM (NET_ADAPTER_BATCH_MAX + 1)

// See NetBridgeBackend_t.RxRelease.
static oserr_t
__BackendRxRelease(
    _In_    void*                 context,
    _In_    uuid_t                device,
    _In_    uint32_t              port,
    _In_    uint64_t              instance,
    _InOut_ NetAdapterRxPacket_t* packet)
{
    return NetworkAdapterRegistryRxRelease(device, port, instance, packet);
}

// See NetBridgeBackend_t.TxAcquire.
static oserr_t
__BackendTxAcquire(
    _In_  void*                 context,
    _In_  uuid_t                device,
    _In_  uint32_t              port,
    _In_  uint64_t              instance,
    _Out_ NetAdapterTxPacket_t* packetOut)
{
    return NetworkAdapterRegistryTxAcquire(device, port, instance, packetOut);
}

// See NetBridgeBackend_t.TxSubmit.
static oserr_t
__BackendTxSubmit(
    _In_    void*                 context,
    _In_    uuid_t                device,
    _In_    uint32_t              port,
    _In_    uint64_t              instance,
    _InOut_ NetAdapterTxPacket_t* packet,
    _In_    uint32_t              length,
    _In_    uint64_t              cookie)
{
    return NetworkAdapterRegistryTxSubmit(device, port, instance, packet, length, cookie);
}

// See NetBridgeBackend_t.TxCancel.
static oserr_t
__BackendTxCancel(
    _In_    void*                 context,
    _In_    uuid_t                device,
    _In_    uint32_t              port,
    _In_    uint64_t              instance,
    _InOut_ NetAdapterTxPacket_t* packet)
{
    return NetworkAdapterRegistryTxCancel(device, port, instance, packet);
}

void
NetworkRuntimeGetBackend(
    _In_  NetworkRuntime_t*   runtime,
    _Out_ NetBridgeBackend_t* backendOut)
{
    *backendOut = (NetBridgeBackend_t) {
        .Context = runtime,
        .RxRelease = __BackendRxRelease,
        .TxAcquire = __BackendTxAcquire,
        .TxSubmit = __BackendTxSubmit,
        .TxCancel = __BackendTxCancel
    };
}

// Tells if a driver message can be read now. None is read while the list of waiting
// frames has fewer than __MESSAGE_ROOM free places, so every frame of a message
// finds a record. The messages then stay with the drivers. Their
// devices run out of receive buffers and drop frames, which costs this worker
// nothing. Each frame that the stack takes from the list makes room again.
//
// The list is only this full while the stack has frames to take, so the worker
// does not sleep on a message that waits here.
static bool
__AdaptersHaveMessage(
    _In_ void*    context,
    _In_ uint64_t now)
{
    NetworkRuntime_t* runtime = context;

    if (!NetBridgeRxHasRoom(NetCoreGetBridge(runtime->Core), __MESSAGE_ROOM)) {
        return false;
    }
    return NetworkAdapterRegistryHasMessage();
}

// Reads the message that __AdaptersHaveMessage found.
static void
__AdaptersRunOne(
    _In_ void*    context,
    _In_ uint64_t now)
{
    NetworkAdapterRegistryRunMessage(now);
}

void
NetworkRuntimeGetAdapterSource(
    _In_  NetworkRuntime_t*     runtime,
    _Out_ NetSchedulerSource_t* sourceOut)
{
    // The source has no deadline. The times of the sessions belong to the end of
    // the pass, see NetworkAdapterRegistryNextDeadline.
    *sourceOut = (NetSchedulerSource_t) {
        .Context = runtime,
        .HasWork = __AdaptersHaveMessage,
        .RunOne = __AdaptersRunOne,
        .Quota = NET_ADAPTER_MESSAGE_QUOTA
    };
}
