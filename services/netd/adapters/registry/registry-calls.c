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
 * RX packet calls, the snapshot, starting and stopping, closing and retrying a
 * port.
 *
 * Each call checks that the registry is initialized, takes the registry lock,
 * finds the port or the session of the given instance, passes the request to
 * the session core and gives the lock back. All of them except
 * NetworkAdapterRegistryTxAcquire then wake the registry worker, which does
 * the rest. Callers must not hold the registry lock, because it is not
 * recursive. That is why hooks and adapter callbacks, which already run with
 * the lock held, must never call these functions.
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

    // No worker wake needed here because acquiring a slot queues nothing for the driver yet.
    NetworkAdapterRegistryLock();
    entry = NetworkAdapterRegistryFindSessionLocked(device, port, instance);
    if (entry) {
        status = NetAdapterTxAcquire(entry->Adapter, packetOut);
    }
    NetworkAdapterRegistryUnlock();
    return status;
}

oserr_t
NetworkAdapterRegistryTxSubmit(
    _In_ uuid_t                device,
    _In_ uint32_t              port,
    _In_ uint64_t              instance,
    _In_ NetAdapterTxPacket_t* packet,
    _In_ uint32_t              length,
    _In_ uint64_t              cookie)
{
    struct AdapterEntry* entry;
    oserr_t              status = OS_ENOENT;

    if (!NetworkAdapterRegistryIsInitialized()) {
        return OS_ENOTSUPPORTED;
    }

    NetworkAdapterRegistryLock();
    entry = NetworkAdapterRegistryFindSessionLocked(device, port, instance);
    if (entry) {
        status = NetAdapterTxSubmit(entry->Adapter, packet, length, cookie);
    }
    NetworkAdapterRegistryUnlock();
    NetworkAdapterRegistryWakeWorker();
    return status;
}

oserr_t
NetworkAdapterRegistryTxCancel(
    _In_ uuid_t                device,
    _In_ uint32_t              port,
    _In_ uint64_t              instance,
    _In_ NetAdapterTxPacket_t* packet)
{
    struct AdapterEntry* entry;
    oserr_t              status = OS_ENOENT;

    if (!NetworkAdapterRegistryIsInitialized()) {
        return OS_ENOTSUPPORTED;
    }
    
    NetworkAdapterRegistryLock();
    // Removed ports stay in g_adapters until every held packet returns, so
    // cancel still finds the adapter after device removal.
    entry = NetworkAdapterRegistryFindSessionLocked(device, port, instance);
    if (entry) {
        status = NetAdapterTxCancel(entry->Adapter, packet);
    }
    NetworkAdapterRegistryUnlock();
    NetworkAdapterRegistryWakeWorker();
    return status;
}

oserr_t
NetworkAdapterRegistryRxRelease(
    _In_ uuid_t                device,
    _In_ uint32_t              port,
    _In_ uint64_t              instance,
    _In_ NetAdapterRxPacket_t* packet)
{
    struct AdapterEntry* entry;
    oserr_t              status = OS_ENOENT;

    if (!NetworkAdapterRegistryIsInitialized()) {
        return OS_ENOTSUPPORTED;
    }

    // Kept RX packets hold the removed entry open until the final release.
    NetworkAdapterRegistryLock();
    entry = NetworkAdapterRegistryFindSessionLocked(device, port, instance);
    if (entry) {
        status = NetAdapterRxRelease(
            entry->Adapter,
            packet
        );
    }
    NetworkAdapterRegistryUnlock();

    // Wake the worker so freed RX slots can be posted back to the driver.
    NetworkAdapterRegistryWakeWorker();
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

    NetworkAdapterRegistryLock();
    entry = NetworkAdapterRegistryFindPortLocked(device, port);
    if (entry) {
        if (entry->Adapter) {
            NetAdapterSnapshot(entry->Adapter, snapshotOut);
            snapshotOut->InstanceId = entry->InstanceId;
            NetAdapterRefreshCounters(entry->Adapter);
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
    NetworkAdapterRegistryUnlock();

    NetworkAdapterRegistryWakeWorker();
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

    NetworkAdapterRegistryLock();
    entry = NetworkAdapterRegistryFindPortLocked(device, port);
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
    } else {
        TRACE("NetworkAdapterRegistrySetRunning: port not found device=%u port=%u", device, port);
    }
    NetworkAdapterRegistryUnlock();
    
    NetworkAdapterRegistryWakeWorker();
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
    
    NetworkAdapterRegistryLock();
    entry = NetworkAdapterRegistryFindPortLocked(device, port);
    if (entry) {
        NetworkAdapterRegistryClosePortLocked(entry);
        status = OS_EOK;
    } else {
        TRACE("NetworkAdapterRegistryClose: port not found device=%u port=%u", device, port);
    }
    NetworkAdapterRegistryUnlock();
    
    // Notify the worker thread of the state change.
    NetworkAdapterRegistryWakeWorker();
    return status;
}

oserr_t
NetworkAdapterRegistryRetry(
    _In_ uuid_t   device,
    _In_ uint32_t port)
{
    struct AdapterEntry* entry;
    oserr_t              status = OS_ENOENT;
    TRACE("NetworkAdapterRegistryRetry: device=%u port=%u", device, port);

    if (!NetworkAdapterRegistryIsInitialized()) {
        return OS_ENOTSUPPORTED;
    }
    
    NetworkAdapterRegistryLock();
    entry = NetworkAdapterRegistryFindPortLocked(device, port);
    if (entry) {
        if (entry->Adapter) {
            status = NetAdapterRetry(entry->Adapter);
        } else {
            TRACE("NetworkAdapterRegistryRetry: adapter not yet allocated device=%u port=%u",
                  device, port);
            status = OS_EBUSY;
        }
    } else {
        TRACE("NetworkAdapterRegistryRetry: port not found device=%u port=%u", device, port);
    }
    NetworkAdapterRegistryUnlock();
    
    // Notify the worker thread of the request.
    NetworkAdapterRegistryWakeWorker();
    return status;
}
