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
 * RX and TX batch building for one adapter session.
 *
 * A batch holds at most the number of packets agreed with the driver. This
 * file picks the leases that go into the next batch and fills in the batch
 * request. The registry sends the request over Gracht (registry/transport.c).
 */

#include <ddk/utils.h>
#include "session-private.h"

static oserr_t
__AcquireBatchLease(
    _In_ NetAdapterSession_t*   adapter,
    _In_ bool                   rx,
    _In_ NetAdapterRequest_t*   request,
    _In_ NetBufferStats_t*      stats,
    _Out_ struct AdapterLease** entryOut)
{
    struct AdapterLease* entry = NULL;
    oserr_t              oserr = OS_EOK;
    NetBufferLease_t     lease;
    
    if (rx) {
        // Stop acquiring RX slots once the posted count hits Rx.Target.
        if (stats->RxOutstanding + request->Count >= adapter->Rx.Target) {
            return OS_EBUSY;
        }
        
        oserr = NetBuffersAcquire(adapter->Buffers, CTT_NETADAPTER_DIRECTION_RX, &lease);
        if (oserr != OS_EOK) {
            return oserr;
        }
        entry = &adapter->Queues[NET_ADAPTER_RX].Leases[lease.Slot];
        
        *entry = (struct AdapterLease){
            .Lease = lease,
            .State = ADAPTER_LEASE_QUEUED,
            .Length = adapter->Mtu + NET_ADAPTER_ETHERNET_HEADER_SIZE
        };
    } else {
        // Pick the queued TX frame with the lowest Order so frames leave FIFO
        // even when pool slots are reused out of order.
        for (uint32_t i = 0; i < adapter->Queues[NET_ADAPTER_TX].Slots; ++i) {
            struct AdapterLease* candidate = &adapter->Queues[NET_ADAPTER_TX].Leases[i];
            if (candidate->State == ADAPTER_LEASE_QUEUED &&
                (!entry || candidate->Order < entry->Order)) {
                entry = candidate;
            }
        }
        if (!entry) {
            return OS_EBUSY;
        }
    }

    *entryOut = entry;
    return oserr;
}

static void
__ReleaseBatchLease(
    _In_ NetAdapterSession_t* adapter,
    _In_ bool                 rx,
    _In_ struct AdapterLease* entry)
{
    oserr_t oserr;

    // Only newly acquired RX slots are released on prepare failure. TX frames
    // stay queued for the next batch attempt.
    if (!rx) {
        return;
    }

    // The lease record is cleared either way, so the slot is not posted. A
    // slot that the pool did not take back is lost until the session closes.
    oserr = NetBuffersRelease(adapter->Buffers, &entry->Lease);
    if (oserr != OS_EOK) {
        WARNING("NET-ADAPTER: device %u port %u: giving back RX slot %u after a failed batch failed: %u",
                adapter->Device, adapter->Port, entry->Lease.Slot, oserr);
    }
    memset(entry, 0, sizeof(*entry));
}

oserr_t
NetAdapterBuildBatch(
    _In_ NetAdapterSession_t* adapter,
    _In_ bool                 rx,
    _In_ NetAdapterRequest_t* request)
{
    NetBufferStats_t stats;
    
    NetBuffersGetStats(adapter->Buffers, &stats);
    if (adapter->Window.NextBatch == UINT64_MAX) {
        return OS_EOVERFLOW;
    }
    
    request->Count = 0;
    while (request->Count < adapter->Window.BatchSize) {
        struct AdapterLease* entry = NULL;
        oserr_t              oserr = OS_EOK;

        oserr = __AcquireBatchLease(adapter, rx, request, &stats, &entry);
        if (oserr == OS_EBUSY) {
            break;
        } else if (oserr != OS_EOK) {
            return oserr;
        }

        // Mark the slot PENDING in the buffer manager before returning so it
        // stays protected even if the IPC send fails or times out.
        oserr = NetBuffersPrepare(
            adapter->Buffers,
            &entry->Lease,
            entry->Length,
            &request->Packets[request->Count]
        );
        if (oserr != OS_EOK) {
            __ReleaseBatchLease(adapter, rx, entry);
            if (oserr == OS_EBUSY) {
                break;
            }
            return oserr;
        }
        
        // A TX frame that asked for a checksum carries the request. Submit
        // only kept it when the session enabled the TX checksum offload.
        if (!rx && entry->Checksum.Start) {
            struct ctt_netadapter_packet* packet = &request->Packets[request->Count];

            packet->flags = CTT_NETADAPTER_PACKET_FLAG_TX_CHECKSUM;
            if (entry->Checksum.Udp) {
                packet->flags |= CTT_NETADAPTER_PACKET_FLAG_TX_CHECKSUM_UDP;
            }
            packet->checksum_start = entry->Checksum.Start;
            packet->checksum_offset = entry->Checksum.Offset;
        }

        entry->State = ADAPTER_LEASE_PREPARED;
        request->Count++;
    }
    
    if (!request->Count) {
        return OS_ENOENT;
    }
    
    request->Operation = rx ? SERVICE_CTT_NETADAPTER_POST_RX_BATCH_ID
                            : SERVICE_CTT_NETADAPTER_SUBMIT_TX_BATCH_ID;
    request->Value = adapter->Window.NextBatch;
    return OS_EOK;
}

struct AdapterBatch*
NetAdapterFindBatch(
    _In_ NetAdapterSession_t* adapter,
    _In_ uint64_t             id)
{
    for (uint32_t i = 0; i < adapter->Window.Size; ++i) {
        if (adapter->Window.Batches[i].State != ADAPTER_BATCH_FREE &&
            adapter->Window.Batches[i].Request.Value == id) {
            return &adapter->Window.Batches[i];
        }
    }
    return NULL;
}
