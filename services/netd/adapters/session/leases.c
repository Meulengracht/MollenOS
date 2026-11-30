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
 * Packet leases of one adapter session.
 *
 * A lease is the record the session keeps for one pool slot that is in use.
 * This file finds the lease of a packet, completes it when the driver reports
 * the packet done, hands the result to the consumer and gives the slot back to
 * the pool. It also cancels the TX frames that were queued but never sent.
 */

#include <ddk/utils.h>
#include "session-private.h"

static bool
__IsLeaseValid(
    _In_ NetAdapterSession_t*    adapter,
    _In_ const NetBufferLease_t* lease)
{
    // Require a nonzero sequence, valid direction, and an exact match on the
    // active session ID and generation.
    if (!lease->Session.id || !lease->Sequence ||
        (lease->Direction != CTT_NETADAPTER_DIRECTION_TX &&
         lease->Direction != CTT_NETADAPTER_DIRECTION_RX) ||
        lease->Session.id != adapter->Session.id ||
        lease->Session.generation != adapter->Session.generation) {
        return false;
    }
    return true;
}

struct AdapterLease*
NetAdapterFindLease(
    _In_ NetAdapterSession_t*    adapter,
    _In_ const NetBufferLease_t* lease)
{
    struct AdapterLease* entry;
    int                  index;

    if (!adapter || !lease || !adapter->Buffers) {
        return NULL;
    }

    // Check session identity first so a lease from an old session cannot match
    // an entry that happens to share the same slot and sequence number.
    if (!__IsLeaseValid(adapter, lease)) {
        return NULL;
    }

    index = lease->Direction == CTT_NETADAPTER_DIRECTION_TX ? NET_ADAPTER_TX : NET_ADAPTER_RX;
    if (!adapter->Queues[index].Leases || lease->Slot >= adapter->Queues[index].Slots) {
        return NULL;
    }
    
    entry = &adapter->Queues[index].Leases[lease->Slot];
    if (entry->State == ADAPTER_LEASE_FREE) {
        return NULL;
    }

    return entry->Lease.Sequence == lease->Sequence ? entry : NULL;
}

struct AdapterLease*
NetAdapterFindPacketLease(
    _In_ NetAdapterSession_t*              adapter,
    _In_ const NetAdapterPacketIdentity_t* identity,
    _In_ enum ctt_netadapter_direction     direction,
    _In_ enum AdapterLeaseState            state)
{
    struct AdapterLease* entry;

    if (!___PacketHasBacking(adapter, identity, NET_ADAPTER_PACKET_POOL)) {
        return NULL;
    }

    if (identity->Storage.Pool.Direction != direction) {
        return NULL;
    }

    entry = NetAdapterFindLease(adapter, &identity->Storage.Pool);
    if (entry == NULL) {
        return NULL;
    }

    return entry->State == state ? entry : NULL;
}

oserr_t
NetAdapterReleaseLease(
    _In_ NetAdapterSession_t* adapter,
    _In_ struct AdapterLease* entry,
    _In_ oserr_t              status,
    _In_ bool                 receive)
{
    NetBufferView_t view;
    oserr_t         result;

    if (entry->State == ADAPTER_LEASE_RX_RETAINED) {
        // Consumer holds this packet and must return it via NetAdapterRxRelease.
        return OS_EEXISTS;
    }

    if (!__AdapterLeaseIsManagedByWorker(entry)) {
        // Callers control TX_BUILDING and FREE slots, so the worker leaves them alone.
        return OS_EBUSY;
    }
    
    result = NetBuffersView(adapter->Buffers, &entry->Lease, &view);
    if (result != OS_EOK) {
        return result;
    }
    
    if (entry->Lease.Direction == CTT_NETADAPTER_DIRECTION_TX) {
        if (adapter->Callbacks.Transmitted) {
            adapter->Callbacks.Transmitted(adapter->Callbacks.Context, entry->Cookie, status);
        }
    } else if (receive && status == OS_EOK) {
        // If the consumer keeps the pool slot itself, leave it held and return now.
        if (NetAdapterDeliverReceive(adapter, entry, &view)) {
            return OS_EOK;
        }
    }
    
    result = NetBuffersRelease(adapter->Buffers, &entry->Lease);
    if (result == OS_EOK) {
        memset(entry, 0, sizeof(*entry));
    }
    return result;
}

oserr_t
NetAdapterReleaseCompletedLease(
    _In_ NetAdapterSession_t*    adapter,
    _In_ const NetBufferLease_t* lease)
{
    struct AdapterLease* entry = NetAdapterFindLease(adapter, lease);
    NetBufferView_t      view;
    oserr_t              oserr;
    
    if (!entry) {
        return OS_EPROTOCOL;
    }

    oserr = NetBuffersView(adapter->Buffers, lease, &view);
    if (oserr != OS_EOK || !view.Completed) {
        return OS_EPROTOCOL;
    }

    // Stop offering newly completed RX packets once a session close begins.
    return NetAdapterReleaseLease(
        adapter,
        entry,
        view.Detail,
        !adapter->Intent.CloseRequested
    );
}

oserr_t
NetAdapterCompletePacket(
    _In_ NetAdapterSession_t*                    adapter,
    _In_ const struct ctt_netadapter_completion* completion)
{
    NetBufferLease_t lease;
    bool             ready;
    oserr_t          oserr;
            
    oserr = NetBuffersComplete(
        adapter->Buffers,
        &adapter->Session,
        completion,
        &lease,
        &ready
    );
    
    // Duplicate completions return OS_EEXISTS. Wait silently if !ready because
    // the admission reply has not arrived yet.
    if (oserr == OS_EEXISTS) {
        return OS_EOK;
    } else if (oserr != OS_EOK) {
        return oserr;
    } else if (!ready) {
        return OS_EOK;
    }
    
    return NetAdapterReleaseCompletedLease(adapter, &lease);
}

void
NetAdapterCancelQueued(
    _In_ NetAdapterSession_t* adapter)
{
    struct AdapterQueue* tx = &adapter->Queues[NET_ADAPTER_TX];
    oserr_t              oserr;

    if (!tx->Leases) {
        return;
    }
    
    // Only cancel frames still waiting in the local queue. Frames already packed
    // into batches (PREPARED) stay untouched until completed or session close.
    // A frame that cannot be released keeps its slot, and the others still go.
    for (uint32_t i = 0; i < tx->Slots; ++i) {
        struct AdapterLease* entry = &tx->Leases[i];
        if (entry->State != ADAPTER_LEASE_QUEUED) {
            continue;
        }

        oserr = NetAdapterReleaseLease(adapter, entry, OS_ECANCELLED, false);
        if (oserr != OS_EOK) {
            WARNING("NET-ADAPTER: device %u port %u: cancelling the queued frame in TX slot %u failed: %u",
                    adapter->Device, adapter->Port, i, oserr);
        }
    }
}
