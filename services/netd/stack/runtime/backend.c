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
 * The backend of the bridge (NetBridgeBackend_t) on the real adapter registry.
 * The operations of the table take a context and the NetworkAdapterRegistry*
 * functions have none, so each operation below drops it and calls the
 * registry.
 */

#include "runtime-private.h"
#include "../../adapters/registry/registry.h"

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
