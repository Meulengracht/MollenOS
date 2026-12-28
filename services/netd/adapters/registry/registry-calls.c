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
 * The public registry calls that act on the session of one port: the TX and
 * RX packet calls, the snapshot, starting and stopping, and closing a port.
 *
 * Each call checks that the registry is initialized, finds the port or the session
 * of the given instance and passes the request to the session core. All of them
 * except NetworkAdapterRegistryTxAcquire also mark the port as changed. Only the
 * stack worker makes these calls, inside a pass, and it does the rest at the end of
 * that pass. So the mark is enough and nobody has to be woken. Another thread hands
 * the worker a function that makes the call (NetworkRuntimeCallWorker). Hooks and
 * adapter callbacks run while a session is in the middle of a step, so they must
 * never call these functions.
 */

//#define __TRACE

#include <ddk/utils.h>
#include <string.h>

#include "registry-private.h"

oserr_t
NetworkAdapterRegistryTxAcquire(
    _In_ uuid_t                 device,
    _In_ uint32_t               port,
    _In_ uint64_t               instance,
    _Out_ NetAdapterTxPacket_t* packetOut)
{
    struct AdapterEntry* entry;
    oserr_t              status = OS_ENOENT;

    if (!packetOut) {
        return OS_EINVALPARAMS;
    }

    memset(packetOut, 0, sizeof(*packetOut));
    
    if (!NetworkAdapterRegistryIsInitialized()) {
        return OS_ENOTSUPPORTED;
    }

    // The port is not marked, because acquiring a slot queues nothing for the driver yet.
    entry = NetworkAdapterRegistryFindSession(device, port, instance);
    if (entry) {
        status = NetAdapterTxAcquire(entry->Adapter, packetOut);
    }
    return status;
}

oserr_t
NetworkAdapterRegistryTxSubmit(
    _In_ uuid_t                   device,
    _In_ uint32_t                 port,
    _In_ uint64_t                 instance,
    _InOut_ NetAdapterTxPacket_t* packet,
    _In_ uint32_t                 length,
    _In_ uint64_t                 cookie)
{
    struct AdapterEntry* entry;
    oserr_t              status = OS_ENOENT;

    if (!NetworkAdapterRegistryIsInitialized()) {
        return OS_ENOTSUPPORTED;
    }

    entry = NetworkAdapterRegistryFindSession(device, port, instance);
    if (entry) {
        status = NetAdapterTxSubmit(entry->Adapter, packet, length, cookie);
        NetworkAdapterRegistryMarkPort(entry);
    }
    return status;
}

oserr_t
NetworkAdapterRegistryTxCancel(
    _In_ uuid_t                   device,
    _In_ uint32_t                 port,
    _In_ uint64_t                 instance,
    _InOut_ NetAdapterTxPacket_t* packet)
{
    struct AdapterEntry* entry;
    oserr_t              status = OS_ENOENT;

    if (!NetworkAdapterRegistryIsInitialized()) {
        return OS_ENOTSUPPORTED;
    }

    // Removed ports stay in g_adapters until every held packet returns, so
    // cancel still finds the adapter after device removal.
    entry = NetworkAdapterRegistryFindSession(device, port, instance);
    if (entry) {
        status = NetAdapterTxCancel(entry->Adapter, packet);
        NetworkAdapterRegistryMarkPort(entry);
    }
    return status;
}

oserr_t
NetworkAdapterRegistryRxRelease(
    _In_ uuid_t                   device,
    _In_ uint32_t                 port,
    _In_ uint64_t                 instance,
    _InOut_ NetAdapterRxPacket_t* packet)
{
    struct AdapterEntry* entry;
    oserr_t              status = OS_ENOENT;

    if (!NetworkAdapterRegistryIsInitialized()) {
        return OS_ENOTSUPPORTED;
    }

    // Kept RX packets hold the removed entry open until the final release.
    entry = NetworkAdapterRegistryFindSession(device, port, instance);
    if (entry) {
        status = NetAdapterRxRelease(
            entry->Adapter,
            packet
        );
        NetworkAdapterRegistryMarkPort(entry);
    }

    // The freed RX slot is posted back to the driver at the end of the pass.
    return status;
}

oserr_t
NetworkAdapterRegistrySnapshot(
    _In_ uuid_t                 device,
    _In_ uint32_t               port,
    _Out_ NetAdapterSnapshot_t* snapshotOut)
{
    struct AdapterEntry* entry;
    oserr_t              status = OS_ENOENT;
    TRACE("NetworkAdapterRegistrySnapshot: device=%u port=%u", device, port);
    
    if (!snapshotOut) {
        return OS_EINVALPARAMS;
    }
    
    if (!NetworkAdapterRegistryIsInitialized()) {
        return OS_ENOTSUPPORTED;
    }

    entry = NetworkAdapterRegistryFindPort(device, port);
    if (entry) {
        if (entry->Adapter) {
            NetAdapterSnapshot(entry->Adapter, snapshotOut);
            snapshotOut->InstanceId = entry->InstanceId;
            NetAdapterRefreshCounters(entry->Adapter);
            NetworkAdapterRegistryMarkPort(entry);
        } else {
            // Port is discovered but still waiting to attach. Report an empty
            // snapshot in NET_ADAPTER_INFO so callers get clean zeroes.
            TRACE("NetworkAdapterRegistrySnapshot: adapter not yet allocated device=%u port=%u",
                  device, port);
            memset(snapshotOut, 0, sizeof(*snapshotOut));
            snapshotOut->State = NET_ADAPTER_INFO;
        }
        status = OS_EOK;
    } else {
        TRACE("NetworkAdapterRegistrySnapshot: port not found device=%u port=%u", device, port);
    }
    return status;
}

oserr_t
NetworkAdapterRegistrySetRunning(
    _In_ uuid_t   device,
    _In_ uint32_t port,
    _In_ bool     start)
{
    struct AdapterEntry* entry;
    oserr_t              status = OS_ENOENT;
    TRACE("NetworkAdapterRegistrySetRunning: device=%u port=%u %s",
          device, port, start ? "start" : "stop");

    if (!NetworkAdapterRegistryIsInitialized()) {
        return OS_ENOTSUPPORTED;
    }

    entry = NetworkAdapterRegistryFindPort(device, port);
    if (entry != NULL && entry->Adapter == NULL) {
        // Port is discovered, though its adapter object has not been created yet.
        TRACE("NetworkAdapterRegistrySetRunning: adapter not yet allocated device=%u port=%u",
              device, port);
        status = OS_EBUSY;
    } else if (entry != NULL) {
        if (start) {
            status = NetAdapterStart(entry->Adapter);
            if (status != OS_EOK) {
                WARNING("NetworkAdapterRegistrySetRunning: failed to start device=%u port=%u status=%i",
                        device, port, status);
            }
        } else {
            NetAdapterStop(entry->Adapter);
            status = OS_EOK;
        }
        NetworkAdapterRegistryMarkPort(entry);
    } else {
        TRACE("NetworkAdapterRegistrySetRunning: port not found device=%u port=%u", device, port);
    }
    return status;
}

oserr_t
NetworkAdapterRegistryClose(
    _In_ uuid_t   device,
    _In_ uint32_t port)
{
    struct AdapterEntry* entry;
    oserr_t              status = OS_ENOENT;

    TRACE("NetworkAdapterRegistryClose: device=%u port=%u", device, port);
    if (!NetworkAdapterRegistryIsInitialized()) {
        return OS_ENOTSUPPORTED;
    }
    
    entry = NetworkAdapterRegistryFindPort(device, port);
    if (entry) {
        NetworkAdapterRegistryClosePort(entry);
        status = OS_EOK;
    } else {
        TRACE("NetworkAdapterRegistryClose: port not found device=%u port=%u", device, port);
    }
    return status;
}
