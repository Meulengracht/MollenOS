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
 * Receiving into the receive pipes of the datagram sockets, and the
 * notifications for both kinds of sockets. Everything here runs on the stack
 * worker. stream.c receives for the stream sockets.
 *
 * A received datagram is written as one packet: a struct packethdr, the
 * source as an AF_INET struct sockaddr_in and the payload, which the client
 * reads with OSSocketRecv (librt/libos/services/net.c). A reserved packet in
 * a streambuffer cannot be cancelled. NetPacketCheckCopy therefore checks the
 * payload against the pipe buffer first, before
 * streambuffer_write_packet_start takes room, and NetPacketCopyTo then writes
 * the bytes straight into the one or two spans from
 * streambuffer_packet_spans. A full pipe drops the datagram.
 *
 * Ending the packet wakes a client that sleeps in a read of the pipe. A client
 * that waits in an I/O set learns of new datagrams from the Notify hook, which
 * the layer calls at the end of the pass, once per socket for everything it
 * received in the pass (NetInetNotifyReceived).
 */

#include "inet-private.h"
#include <ddk/byteorder.h>
#include <ddk/utils.h>
#include <string.h>

static streambuffer_rw_options_t g_noBlock = { .flags = STREAMBUFFER_NO_BLOCK };

#ifdef NET_CORE_TEST_HOOKS
bool NetInetTestFailReceiveCopy;
#endif

// Writes the source of a datagram as an AF_INET struct sockaddr_in.
static void
__WriteSource(
    _Out_ struct sockaddr*        address,
    _In_  const NetUdpDatagram_t* datagram)
{
    uint8_t* data = (uint8_t*)address->sa_data;

    memset(address, 0, NET_INET_SOCKADDR_SIZE);
    address->sa_len = (uint8_t)NET_INET_SOCKADDR_SIZE;
    address->sa_family = AF_INET;
    DDKWriteBe16(&data[NET_INET_SOCKADDR_PORT], datagram->SourcePort);
    memcpy(&data[NET_INET_SOCKADDR_ADDRESS], datagram->Source.Bytes, NET_IPV4_SIZE);
}

// Copies payload directly into the reserved ring spans of packet.
static oserr_t
__CopyPayload(
    _In_    NetPacketContext_t*        packets,
    _In_    const NetPacketRef_t*      payload,
    _In_    uint32_t                   length,
    _InOut_ streambuffer_packet_ctx_t* packet)
{
    streambuffer_span_t spans[2];
    uint32_t            offset = 0;
    int                 count;
    int                 i;
    oserr_t             oserr;

    count = streambuffer_packet_spans(packet, length, spans);
    for (i = 0; i < count; i++) {
        oserr = NetPacketCopyTo(
            packets,
            payload,
            offset,
            (uint32_t)spans[i].length,
            spans[i].data,
            spans[i].length
        );
        if (oserr != OS_EOK) {
            ERROR("NET-INET: copying a received datagram failed: %u", oserr);
            return oserr;
        }
        offset += (uint32_t)spans[i].length;
    }
    return OS_EOK;
}

// Writes one datagram into a receive pipe. Returns the reason it was dropped,
// or NET_INET_RECEIVE_DROP_COUNT if it was written.
static enum NetInetReceiveDrop
__WriteDatagram(
    _In_ NetInet_t*              inet,
    _In_ NetInetRecord_t*        record,
    _In_ NetPacketContext_t*     packets,
    _In_ const NetPacketRef_t*   payload,
    _In_ const NetUdpDatagram_t* datagram)
{
    struct packethdr          header;
    struct sockaddr           source;
    streambuffer_packet_ctx_t packet;
    uint32_t                  length;
    size_t                    total;
    oserr_t                   oserr;

    oserr = NetPacketGetLength(packets, payload, &length);
    if (oserr != OS_EOK) {
        ERROR("NET-INET: reading the length of a received datagram failed: %u", oserr);
        return NET_INET_RECEIVE_DROP_INTERNAL;
    }

    // A reserved streambuffer packet cannot be cancelled, so validate payload
    // against the pipe buffer before reserving space.
#ifdef NET_CORE_TEST_HOOKS
    if (NetInetTestFailReceiveCopy) {
        oserr = OS_EUNKNOWN;
    } else
#endif
    {
        oserr = NetPacketCheckCopy(
            packets,
            payload,
            0,
            length,
            record->Receive.Stream->buffer,
            record->Receive.Capacity
        );
    }
    if (oserr != OS_EOK) {
        ERROR("NET-INET: validating a received datagram failed: %u", oserr);
        return NET_INET_RECEIVE_DROP_INTERNAL;
    }

    // A datagram larger than the pipe can hold is refused the same way as
    // one that finds the pipe full.
    if (__builtin_add_overflow(sizeof(header) + NET_INET_SOCKADDR_SIZE, (size_t)length, &total) ||
        streambuffer_write_packet_start(record->Receive.Stream, total, &g_noBlock, &packet) == 0) {
        return NET_INET_RECEIVE_DROP_FULL;
    }

    memset(&header, 0, sizeof(header));
    header.destination = UUID_INVALID;
    header.addresslen = (intmax_t)NET_INET_SOCKADDR_SIZE;
    header.payloadlen = length;
    __WriteSource(&source, datagram);
    streambuffer_write_packet_data(&header, sizeof(header), &packet);
    streambuffer_write_packet_data(&source, NET_INET_SOCKADDR_SIZE, &packet);
    oserr = __CopyPayload(packets, payload, length, &packet);
    if (oserr != OS_EOK) {
        // Payload was validated against Capacity above, so a copy failure here
        // means the shared pipe header changed while writing.
        record->PipeState = NET_INET_PIPES_BROKEN;
        inet->Stats.BrokenPipes++;
        return NET_INET_RECEIVE_DROP_BROKEN_PIPE;
    }
    streambuffer_write_packet_end(&packet);
    return NET_INET_RECEIVE_DROP_COUNT;
}

void
NetInetOnReceive(
    _In_    void*                   context,
    _In_    uint64_t                now,
    _In_    NetPacketContext_t*     packets,
    _InOut_ NetPacketRef_t*         payload,
    _In_    const NetUdpDatagram_t* datagram)
{
    NetInetRecord_t*        record = context;
    NetInet_t*              inet = record->Inet;
    enum NetInetReceiveDrop drop = NET_INET_RECEIVE_DROP_BROKEN_PIPE;

    if (NetInetPipeIsUsable(inet, record, &record->Receive)) {
        drop = __WriteDatagram(inet, record, packets, payload, datagram);
    }

    // The adapter buffer goes back as soon as the bytes are in the pipe.
    NetPacketDiscard(packets, payload, "NET-INET", "a received datagram");
    if (drop != NET_INET_RECEIVE_DROP_COUNT) {
        inet->Stats.ReceiveDropped[drop]++;
        return;
    }
    inet->Stats.Received++;
    inet->NotifyMask |= NetInetBit((uint32_t)(record - inet->Records));
}

void
NetInetNotifyReceived(
    _In_ NetInet_t* inet)
{
    uint64_t mask = inet->NotifyMask;
    uint32_t slot;

    inet->NotifyMask = 0;
    while (mask != 0) {
        slot = (uint32_t)__builtin_ctzll(mask);
        mask &= ~NetInetBit(slot);
        inet->Stats.Notifications++;
        if (inet->Hooks.Notify != NULL) {
            inet->Hooks.Notify(inet->Hooks.Context, inet->Records[slot].Key, NET_INET_EVENT_RECEIVED);
        }
    }
}
