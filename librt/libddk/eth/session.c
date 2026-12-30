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
 */

#include "netadapter-private.h"
#include <os/syslog.h>
#include <stdlib.h>
#include <string.h>

// Zero is an invalid session ID. IDs are never reused during this server lifetime.
static uint64_t g_nextSession = 1;

static oserr_t
__ReserveCloseRecord(
    _InOut_ EthernetDevice_t* device)
{
    EthernetClosedSession_t* records;
    size_t                   capacity;
    size_t                   maximum = SIZE_MAX / sizeof(*records);

    if (device->Common->ClosedCount < device->Common->ClosedCapacity) {
        return OS_EOK;
    }

    if (device->Common->ClosedCount == maximum) {
        return OS_EOVERFLOW;
    }

    // Reserve before opening so close cannot fail for lack of bookkeeping
    // memory. Double the allocation, capped before the byte-size multiplication.
    capacity = device->Common->ClosedCapacity;
    if (!capacity) {
        capacity = ETHERNET_INITIAL_CLOSED_SESSIONS;
    } else {
        capacity = capacity > maximum / 2 ? maximum : capacity * 2;
    }

    records = realloc(device->Common->Closed, capacity * sizeof(EthernetClosedSession_t));
    if (records == NULL) {
        ERROR("__ReserveCloseRecord: device %u allocation failed", device->Common->DeviceId);
        return OS_EOOM;
    }

    device->Common->Closed = records;
    device->Common->ClosedCapacity = capacity;
    return OS_EOK;
}

// Stop the MAC if it was prepared, release both pools and clear the session. An
// error leaves the remaining state in place for another attempt.
static oserr_t
__ReleaseSession(
    _InOut_ EthernetDevice_t* device)
{
    oserr_t status;

    if (device->Common->QueuesPrepared) {
        status = EthernetQueuesReset(device);
        if (status != OS_EOK) {
            return status;
        }
    }

    status = EthernetPoolsDetach(device);
    if (status != OS_EOK) {
        return status;
    }
    memset(&device->Common->Session, 0, sizeof(EthernetSession_t));
    return OS_EOK;
}

// Attach the pools and prepare the MAC. The MAC reads the pools and the features
// of the session while it prepares, so it comes last.
static oserr_t
__SetupSession(
    _InOut_ EthernetDevice_t*                 device,
    _In_    const struct EthernetOpenRequest* request)
{
    EthernetSession_t* session = &device->Common->Session;
    oserr_t            status;

    session->State = ETHERNET_OPENING;
    session->Features = request->Features;
    for (unsigned int i = 0; i < ETHERNET_POOLS; ++i) {
        status = EthernetPoolAttach(device, i, request->Pools[i]);
        if (status != OS_EOK) {
            return status;
        }
    }

    // EthernetQueuesPrepare logs its own failure. A MAC can also report a fault
    // and go on, and such a session could never run.
    status = EthernetQueuesPrepare(device);
    return status == OS_EOK ? session->Fault : status;
}

// Check what the client asks for. Do not accept and silently ignore a value that
// changes the client's expected behavior.
static oserr_t
__ValidateOpenRequest(
    _In_ const EthernetDevice_t*           device,
    _In_ const struct EthernetOpenRequest* request)
{
    // Only features the MAC implements may be enabled.
    if (request->Features & ~device->Common->Info.supported_features) {
        return OS_ENOTSUPPORTED;
    }

    // Pool layouts and queued frames use a fixed 1500-byte MTU. Only directed
    // unicast and broadcast reception are implemented by the MAC filter.
    if (request->Mtu != ETHERNET_MTU ||
        request->Filter != (CTT_NETADAPTER_RX_FILTER_UNICAST | CTT_NETADAPTER_RX_FILTER_BROADCAST)) {
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

// Answer an open while a client has a session. The client that has it gets it
// again when it asks for the same as before. A changed request is not a retry, and
// the session stays as it is.
static oserr_t
__RepeatOpen(
    _In_ const EthernetDevice_t*           device,
    _In_ const struct gracht_message*      message,
    _In_ const struct EthernetOpenRequest* request)
{
    const EthernetSession_t* session = &device->Common->Session;

    if (session->Owner != message->client || session->Principal != message->security.principal) {
        return OS_EBUSY;
    }
    if (session->Features != request->Features) {
        return OS_EINVALPARAMS;
    }
    for (unsigned int i = 0; i < ETHERNET_POOLS; ++i) {
        if (!EthernetPoolMatches(device, i, request->Pools[i])) {
            return OS_EINVALPARAMS;
        }
    }
    return OS_EOK;
}

oserr_t
EthernetOpen(
    _InOut_ EthernetDevice_t*                 device,
    _In_    const struct gracht_message*      message,
    _In_    const struct EthernetOpenRequest* request)
{
    EthernetSession_t* session = &device->Common->Session;
    oserr_t            status;
    oserr_t            releaseStatus;

    status = __ValidateOpenRequest(device, request);
    if (status != OS_EOK) {
        return status;
    }

    if (session->State != ETHERNET_CLOSED && session->State != ETHERNET_OPENING) {
        return __RepeatOpen(device, message, request);
    }

    if (g_nextSession == UINT64_MAX) {
        return OS_EOVERFLOW;
    }

    // OPEN has no operation key. Reusing an already closed endpoint would
    // make a delayed old OPEN indistinguishable from a new one. Require a
    // fresh client endpoint and keep closed-session records for retries.
    for (size_t i = 0; i < device->Common->ClosedCount; ++i) {
        if (device->Common->Closed[i].Owner == message->client) {
            return OS_ENOENT;
        }
    }

    // An earlier open failed and could not release what it had set up. That has to
    // go before the pools can be used again.
    if (session->State == ETHERNET_OPENING) {
        status = __ReleaseSession(device);
        if (status != OS_EOK) {
            WARNING("EthernetOpen: device %u still has the pools of a failed open (%u)",
                device->Common->DeviceId, status);
            return status;
        }
    }

    status = __ReserveCloseRecord(device);
    if (status != OS_EOK) {
        return status;
    }

    // Register the reply endpoint before setting up a session. A failed
    // registration must not consume a session ID or change the link snapshot.
    if (gracht_server_register_client(message)) {
        ERROR("EthernetOpen: device %u client registration failed", device->Common->DeviceId);
        return OS_EOOM;
    }

    status = __SetupSession(device, request);
    if (status != OS_EOK) {
        // The client gets no session, so it can never close this one. No packet was
        // accepted, so the device has no access to the pools. If the release fails,
        // the state stays ETHERNET_OPENING, and the saved fault keeps the MAC from
        // being polled.
        releaseStatus = __ReleaseSession(device);
        if (releaseStatus != OS_EOK) {
            session->Fault = status;
            WARNING("EthernetOpen: device %u failed to open (%u), and the release is deferred (%u)",
                device->Common->DeviceId, status, releaseStatus);
        }
        return status;
    }

    // Link sequence one is the initial snapshot for this session.
    // The server handle distinguishes IDs from a previous module run.
    device->Common->Link.sequence = 1;
    session->Owner = message->client;
    session->Principal = message->security.principal;
    session->Identity = (struct ctt_netadapter_session) {
        g_nextSession++,
        EthernetGeneration()
    };
    session->State = ETHERNET_PREPARED;
    return OS_EOK;
}

bool
EthernetFeatureEnabled(
    _In_ const EthernetDevice_t* device,
    _In_ uint64_t                feature)
{
    // The features are cleared with the session, so none is enabled without one.
    return (device->Common->Session.Features & feature) == feature;
}

oserr_t
EthernetStart(
    _InOut_ EthernetDevice_t* device)
{
    EthernetSession_t* session = &device->Common->Session;
    uint64_t           before;
    oserr_t            status;

    // The client repeats the request when the reply is lost.
    if (session->State == ETHERNET_RUNNING) {
        return OS_EOK;
    }

    // Count the posted RX slots against the minimum that the MAC supplied at
    // registration.
    if (session->State != ETHERNET_PREPARED || session->Fault != OS_EOK ||
        session->Outstanding[ETHERNET_RX] < device->Common->Info.min_rx_slots) {
        return OS_EBUSY;
    }

    // Start may complete slots it could not give to the card. Push those
    // results so the client need not wait for a drain to see them.
    before = session->Progress.highest_completion_sequence;
    status = device->Operations->Start(device);
    if (status == OS_EOK) {
        session->State = ETHERNET_RUNNING;
    } else {
        EthernetFault(device, status);
    }
    EthernetPushCompletions(device, before);
    return status;
}

// Stop device access and release the session's mapped pools. Save its identity
// so repeated closes can succeed without changing a newer session. A successful
// close response confirms cleanup is complete, so no acknowledgements are needed.
oserr_t
EthernetClose(
    _InOut_ EthernetDevice_t* device)
{
    EthernetSession_t*      session = &device->Common->Session;
    EthernetClosedSession_t closed = {
        session->Identity,
        session->Owner,
        session->Principal
    };
    oserr_t                 status;

    session->State = ETHERNET_STOPPING;
    status = __ReleaseSession(device);
    if (status != OS_EOK) {
        return status;
    }

    // Open reserved this record before admitting the session. Closing must not
    // allocate after the hardware and pools have already been released.
    device->Common->Closed[device->Common->ClosedCount++] = closed;
    return OS_EOK;
}

void
EthernetReportReceiveDrop(
    _InOut_ EthernetDevice_t*        device,
    _In_    enum EthernetReceiveDrop reason)
{
    struct ctt_netadapter_counters* counters = &device->Common->Session.Counters;

    switch (reason) {
        case EthernetReceiveFiltered:
            counters->rx_dropped++;
            break;
        case EthernetReceiveNoBuffer:
            counters->rx_no_buffer++;
            break;
        case EthernetReceiveError:
            counters->rx_errors++;
            break;
    }
}

void
EthernetFault(
    _InOut_ EthernetDevice_t* device,
    _In_    oserr_t           status)
{
    if (device->Common->Session.State == ETHERNET_CLOSED || device->Common->Session.Fault != OS_EOK) {
        return;
    }

    device->Common->Session.Fault = status;
    WARNING("EthernetFault: device %u failed (%u)", device->Common->DeviceId, status);

    // Block new packets even if the notification cannot reach the client. The
    // next drain_end repeats the saved status.
    // Close must still confirm that DMA has finished before cleanup. A session that
    // opens has no client yet. Its open fails with the status.
    if (device->Common->Session.State != ETHERNET_OPENING) {
        EthernetSendFault(device, status);
    }
}

oserr_t
EthernetReadCompletions(
    _In_  const EthernetDevice_t*           device,
    _In_  uint64_t                          after,
    _In_  uint32_t                          limit,
    _Out_ struct ctt_netadapter_completion* records,
    _Out_ uint32_t*                         countOut)
{
    const struct ctt_netadapter_progress* progress = &device->Common->Session.Progress;
    uint32_t                              count;

    // reset count even on errors
    *countOut = 0;

    if (after < progress->retired_completion_sequence) {
        return OS_ENOENT;
    }
    if (after > progress->highest_completion_sequence || !limit || limit > ETHERNET_BATCH) {
        return OS_EINVALPARAMS;
    }

    // 'after' is excluded. Sequence after + 1 is stored at index after
    // because the journal starts at zero and sequences start at one.
    count = progress->highest_completion_sequence - after < limit
                ? (uint32_t)(progress->highest_completion_sequence - after) : limit;
    for (uint32_t i = 0; i < count; ++i) {
        records[i] = device->Common->Session.Journal[(after + i) % ETHERNET_JOURNAL];
    }
    *countOut = count;
    return OS_EOK;
}

bool
EthernetDrain(
    _InOut_ EthernetDevice_t*                device,
    _In_    uint64_t                         request,
    _In_    uint64_t                         after,
    _In_    uint32_t                         limit,
    _In_    const struct ctt_netadapter_ack* ack,
    _Out_   EthernetDrain_t*                 result)
{
    EthernetSession_t* session = &device->Common->Session;

    if (request <= session->DrainId) {
        return false;
    }

    // Drain requests use increasing IDs. Recovery after a lost response uses a
    // new ID and the last completion sequence the client actually received.
    session->DrainId = request;

    // Poll completed descriptors during recovery too, so a lost hardware IRQ
    // does not leave slots pending forever. Poll may send independent pushes.
    EthernetPoll(device);

    result->Status = EthernetAcknowledge(device, ack);
    result->Highest = session->Progress.highest_completion_sequence;
    result->Count = 0;
    if (result->Status == OS_EOK) {
        result->Status = EthernetReadCompletions(
            device,
            after,
            limit,
            result->Records,
            &result->Count
        );
    }
    return true;
}

// The client can acknowledge only batches we have accepted and packets we have
// completed. Keep newer records available until the client acknowledges them.
oserr_t
EthernetAcknowledge(
    _InOut_ EthernetDevice_t*                device,
    _In_    const struct ctt_netadapter_ack* ack)
{
    struct ctt_netadapter_progress* progress = &device->Common->Session.Progress;

    // Check both markers before updating either one. A rejected acknowledgement
    // must leave the saved progress unchanged.
    if (ack->through_batch_id > progress->consumed_batch_id ||
        ack->through_completion_sequence > progress->highest_completion_sequence) {
        return OS_EINVALPARAMS;
    }
    if (ack->through_batch_id > progress->retired_batch_id) {
        progress->retired_batch_id = ack->through_batch_id;
    }
    if (ack->through_completion_sequence > progress->retired_completion_sequence) {
        progress->retired_completion_sequence = ack->through_completion_sequence;
    }
    return OS_EOK;
}

// Save one completion in the journal and make the packet slot available again.
// The client can read the saved result if its notification is lost. The
// checksum result is only kept for a successful receive.
static void
__Complete(
    _InOut_ EthernetDevice_t*                device,
    _InOut_ EthernetSlot_t*                  slot,
    _In_    oserr_t                          status,
    _In_    uint32_t                         length,
    _In_    const struct EthernetRxChecksum* checksum)
{
    EthernetSession_t* session = &device->Common->Session;
    enum ctt_netadapter_direction direction;
    uint64_t sequence;
    oserr_t  dmaStatus;
    uint32_t flags = 0;
    uint16_t sum = 0;

    if (!slot->Owned) {
        // No completion is pending for this slot. Leave its counters unchanged.
        return;
    }

    // The card must have no access left once the client gets the slot back.
    // The MAC confirmed that the transfer finished or the card stopped, so a
    // range it left open is ended without keeping any received bytes. If
    // that fails, the pool release tries again before unmapping the slot.
    if (slot->DmaState == ETHERNET_SLOT_DMA_OPEN) {
        dmaStatus = EthernetPacketEndDma(slot, 0);
        if (dmaStatus != OS_EOK) {
            ERROR("EthernetComplete: device %u slot %u could not be taken back from the card: %u",
                device->Common->DeviceId, slot->Packet.id.slot_id, dmaStatus);
            EthernetFault(device, dmaStatus);
        }
    }

    direction = slot->Pool->Direction;
    if (status == OS_EOK && direction == CTT_NETADAPTER_DIRECTION_RX && checksum != NULL &&
        (session->Features & CTT_NETADAPTER_FEATURE_RX_CHECKSUM)) {
        flags = checksum->Flags & (CTT_NETADAPTER_COMPLETION_FLAG_RX_CHECKSUM_VERIFIED |
                                   CTT_NETADAPTER_COMPLETION_FLAG_RX_CHECKSUM_COMPLETE);
        if (flags & CTT_NETADAPTER_COMPLETION_FLAG_RX_CHECKSUM_COMPLETE) {
            sum = checksum->Sum;
        }
    }
    // Admission reserves both journal capacity and sequence space. Completion
    // can therefore run during reset without allocation or another limit check.
    sequence = ++session->Progress.highest_completion_sequence;

    // Protocol sequences start at one, while journal indices start at zero.
    session->Journal[(sequence - 1) % ETHERNET_JOURNAL] =
        (struct ctt_netadapter_completion) {
            .completion_sequence = sequence,
            .direction = direction,
            .id = slot->Packet.id,
            .status = status == OS_EOK          ? CTT_NETADAPTER_COMPLETION_STATUS_SUCCESS
                      : status == OS_ECANCELLED ? CTT_NETADAPTER_COMPLETION_STATUS_CANCELLED
                                                : CTT_NETADAPTER_COMPLETION_STATUS_ERROR,
            .detail = status,
            .length = status == OS_EOK ? length : 0,
            .flags = flags,
            .checksum = sum
        };

    slot->Owned = false;
    session->Outstanding[direction == CTT_NETADAPTER_DIRECTION_TX ? ETHERNET_TX : ETHERNET_RX]--;
    if (status == OS_EOK) {
        if (direction == CTT_NETADAPTER_DIRECTION_TX) {
            session->Counters.tx_packets++;
            session->Counters.tx_bytes += length;
        } else {
            session->Counters.rx_packets++;
            session->Counters.rx_bytes += length;
        }
    } else if (status != OS_ECANCELLED) {
        if (direction == CTT_NETADAPTER_DIRECTION_TX) {
            session->Counters.tx_errors++;
        } else {
            session->Counters.rx_errors++;
        }
    }
}

void
EthernetComplete(
    _InOut_ EthernetDevice_t* device,
    _InOut_ EthernetSlot_t*   slot,
    _In_    oserr_t           status,
    _In_    uint32_t          length)
{
    __Complete(device, slot, status, length, NULL);
}

void
EthernetCompleteReceive(
    _InOut_ EthernetDevice_t*                device,
    _InOut_ EthernetSlot_t*                  slot,
    _In_    uint32_t                         length,
    _In_    const struct EthernetRxChecksum* checksum)
{
    __Complete(device, slot, OS_EOK, length, checksum);
}

// A retried batch must contain the same packet descriptors as the first request.
// Compare the identifiers, buffer range and flags.
static bool
__SamePacket(
    _In_ const struct ctt_netadapter_packet* left,
    _In_ const struct ctt_netadapter_packet* right)
{
    if (left->id.queue_id != right->id.queue_id || left->id.slot_id != right->id.slot_id) {
        return false;
    }
    if (left->id.submission_sequence != right->id.submission_sequence ||
        left->data_offset != right->data_offset || left->length != right->length) {
        return false;
    }
    return left->flags == right->flags && left->checksum_start == right->checksum_start &&
           left->checksum_offset == right->checksum_offset;
}

// Find the packet slot in the pool of the requested direction. Check the slot
// identifier before using it as an array index.
static oserr_t
__FindPacketSlot(
    _In_  EthernetSession_t*                  session,
    _In_  enum ctt_netadapter_direction       direction,
    _In_  const struct ctt_netadapter_packet* packet,
    _Out_ EthernetPool_t**                    poolOut,
    _Out_ EthernetSlot_t**                    slotOut)
{
    EthernetPool_t* pool = &session->Pools[direction == CTT_NETADAPTER_DIRECTION_TX ? ETHERNET_TX : ETHERNET_RX];

    // There is one queue for each direction, queue 0. Slot IDs start at zero.
    if (!pool->Mapped || packet->id.queue_id || packet->id.slot_id >= pool->Description.slot_count) {
        return OS_EINVALPARAMS;
    }

    *poolOut = pool;
    *slotOut = &pool->Slots[packet->id.slot_id];
    return OS_EOK;
}

// Check the checksum request of a TX packet. The flags need the feature, and
// the field the MAC writes must lie after the Ethernet header and within the
// frame. Without the TX_CHECKSUM flag, nothing else may be set.
static bool
__ChecksumRequestValid(
    _In_ const EthernetSession_t*            session,
    _In_ enum ctt_netadapter_direction       direction,
    _In_ const struct ctt_netadapter_packet* packet)
{
    const uint32_t known = CTT_NETADAPTER_PACKET_FLAG_TX_CHECKSUM | CTT_NETADAPTER_PACKET_FLAG_TX_CHECKSUM_UDP;

    if (!(packet->flags & CTT_NETADAPTER_PACKET_FLAG_TX_CHECKSUM)) {
        return !packet->flags && !packet->checksum_start && !packet->checksum_offset;
    }

    if (direction != CTT_NETADAPTER_DIRECTION_TX || (packet->flags & ~known) ||
        !(session->Features & CTT_NETADAPTER_FEATURE_TX_CHECKSUM)) {
        return false;
    }

    // Widen before adding so the client's 16-bit fields cannot wrap.
    return packet->checksum_start >= ETHERNET_HEADER_SIZE &&
           (uint32_t)packet->checksum_start + packet->checksum_offset + 2U <= packet->length;
}

// Packet data must fit within the registered slot, with the MAC's headroom in
// front of it and its tailroom after it. Check the frame size for TX and
// require enough space for a full frame on RX.
static bool
__PacketSizeValid(
    _In_ const EthernetDevice_t*             device,
    _In_ const EthernetPool_t*               pool,
    _In_ enum ctt_netadapter_direction       direction,
    _In_ const struct ctt_netadapter_packet* packet)
{
    const struct ctt_netadapter_info* info = &device->Common->Info;
    uint64_t                          frameAddress;

    if (!__ChecksumRequestValid(&device->Common->Session, direction, packet)) {
        return false;
    }

    // Subtract the validated offset before comparing length so client-supplied
    // values cannot wrap the end.
    if (packet->data_offset < info->required_headroom || packet->data_offset > pool->Description.slot_size) {
        return false;
    }

    if (packet->length > pool->Description.slot_size - packet->data_offset) {
        return false;
    }

    // The frame start must keep the alignment the MAC asked for. Slots and the
    // mapping start at the selected buffer offset, so check the whole offset.
    frameAddress = (uint64_t)pool->BufferOffset +
        (uint64_t)packet->id.slot_id * pool->Description.slot_size + packet->data_offset;
    if (frameAddress & (info->buffer_alignment - 1)) {
        return false;
    }

    // TX must contain the 14-byte destination/source/type header. The FCS is
    // added by the MAC. A short frame is padded by the MAC or its card, which
    // may write the padding into the slot, so the slot must have room for a
    // minimum-size frame.
    if (direction == CTT_NETADAPTER_DIRECTION_TX &&
        (packet->length < ETHERNET_HEADER_SIZE || packet->length > ETHERNET_FRAME_SIZE ||
         pool->Description.slot_size - packet->data_offset < ETHERNET_MIN_FRAME_SIZE)) {
        return false;
    }

    // RX needs room for a full frame and the MAC's tailroom after it, all
    // within the slot.
    if (direction == CTT_NETADAPTER_DIRECTION_RX &&
        (packet->length < ETHERNET_FRAME_SIZE || info->required_tailroom >
            pool->Description.slot_size - packet->data_offset - ETHERNET_FRAME_SIZE)) {
        return false;
    }
    return true;
}

// Check the packet and session state before queueing. Every accepted packet
// needs space in the completion journal before the device can use it.
static oserr_t
__AdmitPacket(
    _InOut_ EthernetDevice_t*                   device,
    _In_    enum ctt_netadapter_direction       direction,
    _In_    const struct ctt_netadapter_packet* packet)
{
    EthernetSession_t* session = &device->Common->Session;
    EthernetPool_t*    pool;
    EthernetSlot_t*    slot;
    oserr_t            status;
    unsigned           index;
    uint32_t           outstanding;

    status = __FindPacketSlot(session, direction, packet, &pool, &slot);
    if (status != OS_EOK) {
        return status;
    }
    if (!packet->id.submission_sequence || packet->id.submission_sequence <= slot->Sequence) {
        return OS_EINVALPARAMS;
    }

    // Save the sequence even if a later check rejects the packet. The same
    // sequence must not be accepted again as a new request.
    slot->Sequence = packet->id.submission_sequence;
    if (slot->Owned) {
        return OS_EBUSY;
    }

    // An earlier packet in this slot was completed while ending its device
    // range failed. The card finished with it then, so end the range now. A
    // slot whose range still cannot be ended is refused.
    if (slot->DmaState == ETHERNET_SLOT_DMA_OPEN) {
        status = EthernetPacketEndDma(slot, 0);
        if (status != OS_EOK) {
            ERROR("__AdmitPacket: device %u slot %u is still held by an earlier transfer: %u",
                device->Common->DeviceId, packet->id.slot_id, status);
            return OS_EBUSY;
        }
    }

    if (!__PacketSizeValid(device, pool, direction, packet)) {
        return OS_EINVALPARAMS;
    }
    if (session->Fault != OS_EOK) {
        return OS_EDEVFAULT;
    }

    if (direction == CTT_NETADAPTER_DIRECTION_TX &&
        device->Common->Link.status != CTT_NETADAPTER_LINK_STATUS_UP) {
        return OS_ENOTCONNECTED;
    }

    index = direction == CTT_NETADAPTER_DIRECTION_TX ? ETHERNET_TX : ETHERNET_RX;
    outstanding = session->Outstanding[ETHERNET_TX] + session->Outstanding[ETHERNET_RX];

    // Pending packets also need journal entries when they finish. Count both
    // directions so a full RX queue cannot consume space promised to TX.
    if (session->Outstanding[index] == ETHERNET_SLOTS ||
        session->Progress.highest_completion_sequence -
                        session->Progress.retired_completion_sequence + outstanding >=
                ETHERNET_JOURNAL) {
        return OS_EBUSY;
    }
    if (session->Progress.highest_completion_sequence >= UINT64_MAX - outstanding) {
        return OS_EOVERFLOW;
    }

    slot->Packet = *packet;

    // Reserve its completion before queueing. Once the device can access the
    // packet, we cannot safely withdraw it.
    slot->Owned = true;
    session->Outstanding[index]++;

    status = EthernetQueuePacket(device, slot);
    if (status == OS_EINPROGRESS) {
        // Hardware may already have seen this packet. Report it as accepted
        // and require a close to end its use safely.
        EthernetFault(device, status);
        return OS_EOK;
    }
    if (status != OS_EOK) {
        // Other submit errors guarantee that the MAC did not queue the packet.
        slot->Owned = false;
        session->Outstanding[index]--;
        if (status == OS_EBUSY && index == ETHERNET_TX) {
            session->Counters.tx_queue_full++;
        }
    }
    return status;
}

// A retry must match the saved batch, including every packet descriptor.
// New batches must follow the last consumed batch and fit within the window.
static oserr_t
__ValidateBatch(
    _In_  EthernetSession_t*                  session,
    _In_  EthernetBatch_t*                    batch,
    _In_  uint64_t                            batchId,
    _In_  const struct ctt_netadapter_packet* packets,
    _In_  uint32_t                            count,
    _In_  enum ctt_netadapter_direction       direction,
    _Out_ bool*                               fresh)
{
    // reset fresh every time
    *fresh = false;

    if (!batchId || batchId <= session->Progress.retired_batch_id) {
        return OS_ENOENT;
    }
    if (!count || count > ETHERNET_BATCH) {
        return OS_EINVALPARAMS;
    }

    if (batchId <= session->Progress.consumed_batch_id) {
        // Check the saved payload before the session state. A retry must never queue
        // the same packet again.
        if (batch->Id != batchId || batch->Direction != direction || batch->Count != count) {
            return OS_EPROTOCOL;
        }

        for (uint32_t i = 0; i < count; ++i) {
            if (!__SamePacket(&batch->Packets[i], &packets[i])) {
                return OS_EPROTOCOL;
            }
        }
        return OS_EOK;
    }

    if (session->State != ETHERNET_PREPARED && session->State != ETHERNET_RUNNING) {
        return OS_EBUSY;
    }

    if (direction == CTT_NETADAPTER_DIRECTION_TX && session->State != ETHERNET_RUNNING) {
        return OS_EBUSY;
    }

    if (batchId != session->Progress.consumed_batch_id + 1) {
        return OS_EBUSY;
    }

    if (batchId - session->Progress.retired_batch_id > ETHERNET_WINDOW) {
        return OS_EBUSY;
    }

    *fresh = true;
    return OS_EOK;
}

// Save the batch and each packet's admission result so we can answer a retry
// after a lost response.
static void
__AdmitBatch(
    _InOut_ EthernetDevice_t*                   device,
    _InOut_ EthernetBatch_t*                    batch,
    _In_    uint64_t                            batchId,
    _In_    const struct ctt_netadapter_packet* packets,
    _In_    uint32_t                            count,
    _In_    enum ctt_netadapter_direction       direction)
{
    EthernetSession_t* session = &device->Common->Session;

    *batch = (EthernetBatch_t) {
        .Id = batchId,
        .Direction = direction,
        .Count = count
    };
    memcpy(batch->Packets, packets, count * sizeof(*packets));

    // Consume the batch even if some packets are rejected. A retry must return
    // the same saved results.
    for (uint32_t i = 0; i < count; ++i) {
        batch->Admissions[i].id = batch->Packets[i].id;
        batch->Admissions[i].status = __AdmitPacket(
            device,
            direction,
            &batch->Packets[i]
        );
    }

    // Every packet of the batch has been offered to the MAC. A MAC that
    // gathers them sends them to its card now.
    EthernetQueueBatchEnd(device);
    session->Progress.consumed_batch_id = batchId;
}

// Process each new batch once. A retry returns the saved admission results
// without queueing the packets again.
oserr_t
EthernetAdmitBatch(
    _InOut_ EthernetDevice_t*                      device,
    _In_    uint64_t                               batchId,
    _In_    const struct ctt_netadapter_ack*        ack,
    _In_    const struct ctt_netadapter_packet*     packets,
    _In_    uint32_t                               count,
    _In_    enum ctt_netadapter_direction          direction,
    _Out_   const struct ctt_netadapter_admission** admissionsOut)
{
    EthernetSession_t* session = &device->Common->Session;
    oserr_t            status;
    EthernetBatch_t*   batch;
    bool               fresh = false;

    *admissionsOut = NULL;

    // Batch IDs start at one. ID zero selects a harmless slot until validation
    // rejects it, without underflowing the index calculation.
    batch = &session->Batches[batchId ? (batchId - 1) % ETHERNET_WINDOW : 0];

    status = EthernetAcknowledge(device, ack);
    if (status != OS_EOK) {
        return status;
    }

    status = __ValidateBatch(
        session,
        batch,
        batchId,
        packets,
        count,
        direction,
        &fresh
    );

    if (fresh) {
        __AdmitBatch(device, batch, batchId, packets, count, direction);
    }

    if (status == OS_EOK) {
        *admissionsOut = batch->Admissions;
    }
    return status;
}
