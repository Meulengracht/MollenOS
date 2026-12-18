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
 * UDP datagram construction and send operations.
 */

#include "udp-private.h"
#include "../../base/packet/checksum.h"
#include <ddk/byteorder.h>
#include <ddk/utils.h>
#include <string.h>

/**
 * Sending.
 */

// Appends the payload of a datagram to its frame, either from a sealed packet
// or from caller memory spans during NetOutputSubmit.
static oserr_t
__WritePayload(
    _In_    const NetUdpSend_t*          send,
    _In_    NetPacketContext_t*          packets,
    _In_    const NetOutputFrameInput_t* input,
    _InOut_ NetFrame_t*                  frame)
{
    uint32_t i;
    oserr_t  oserr;

    if (NetPacketRefIsValid(&input->Payload)) {
        return NetFrameAppendPacket(packets, frame, &input->Payload, 0, input->SegmentLength - NET_UDP_HEADER_SIZE);
    }

    // Spans are valid only while NetOutputSubmit executes. They are cleared
    // immediately afterward, so any unexpected late build appends zero bytes
    // and is rejected by the engine's length check.
    for (i = 0; i < send->SpanCount; i++) {
        if (send->Spans[i].Length == 0) {
            continue;
        }
        oserr = NetFrameAppend(frame, send->Spans[i].Data, send->Spans[i].Length);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }
    return OS_EOK;
}

// Appends the UDP header and payload to a transmit frame. The checksum field
// is preloaded with the folded pseudo-header sum for this attempt's source and
// destination, and the adapter (or netd in software) finishes the checksum. A
// computed zero is stored as 0xFFFF (RFC 768). See NetOutputWriteSegment_t.
static oserr_t
__WriteSegment(
    _In_    void*                        context,
    _In_    uint64_t                     now,
    _In_    NetPacketContext_t*          packets,
    _In_    const NetOutputFrameInput_t* input,
    _InOut_ NetFrame_t*                  frame)
{
    const NetUdpSend_t* send = context;
    NetChecksum_t       pseudo;
    uint8_t             header[NET_UDP_HEADER_SIZE];
    uint32_t            start = NetFrameGetLength(frame);
    oserr_t             oserr;

    NetChecksumInit(&pseudo);
    oserr = NetChecksumAddPseudoIpv4(&pseudo, input->Choice->Source.Bytes, input->Destination->Bytes,
                                     NET_IP_PROTOCOL_UDP, input->SegmentLength);
    if (oserr != OS_EOK) {
        ERROR("NET-UDP: summing the pseudo-header of a datagram failed: %u", oserr);
        return oserr;
    }

    // NetChecksumFinish returns the inverted sum, while hardware offload
    // expects the non-inverted pseudo-header sum.
    DDKWriteBe16(&header[NET_UDP_OFFSET_SOURCE_PORT], send->SourcePort);
    DDKWriteBe16(&header[NET_UDP_OFFSET_DESTINATION_PORT], send->DestinationPort);
    DDKWriteBe16(&header[NET_UDP_OFFSET_LENGTH], (uint16_t)input->SegmentLength);
    DDKWriteBe16(&header[NET_UDP_OFFSET_CHECKSUM], (uint16_t)~NetChecksumFinish(&pseudo));
    oserr = NetFrameAppend(frame, header, sizeof(header));
    if (oserr != OS_EOK) {
        ERROR("NET-UDP: writing the header of a datagram failed: %u", oserr);
        return oserr;
    }

    oserr = NetFrameSetChecksum(frame, start, NET_UDP_OFFSET_CHECKSUM, true);
    if (oserr != OS_EOK) {
        ERROR("NET-UDP: asking for the checksum of a datagram failed: %u", oserr);
        return oserr;
    }

    oserr = __WritePayload(send, packets, input, frame);
    if (oserr != OS_EOK) {
        ERROR("NET-UDP: writing the payload of a datagram failed: %u", oserr);
        return oserr;
    }
    return OS_EOK;
}

// Copies caller payload spans into a sealed packet when the datagram must wait
// in the output engine. See NetOutputStash_t. Releases the packet on failure.
static oserr_t
__StashSpans(
    _In_  void*               context,
    _In_  NetPacketContext_t* packets,
    _Out_ NetPacketRef_t*     payloadOut)
{
    const NetUdpSend_t* send = context;
    NetPacketRef_t      packet = NET_PACKET_REF_INVALID;
    uint32_t            i;
    oserr_t             oserr;

    oserr = NetPacketCreate(packets, 0, &packet);
    if (oserr != OS_EOK) {
        // OS_EBUSY while the packet layer has no descriptor. The output
        // engine logs the stash failure.
        return oserr;
    }
    for (i = 0; i < send->SpanCount; i++) {
        if (send->Spans[i].Length == 0) {
            continue;
        }
        oserr = NetPacketAppendCopy(packets, &packet, send->Spans[i].Data, send->Spans[i].Length);
        if (oserr != OS_EOK) {
            NetPacketDiscard(packets, &packet, "NET-UDP", "a datagram that could not be kept");
            return oserr;
        }
    }
    oserr = NetPacketSeal(packets, &packet);
    if (oserr != OS_EOK) {
        ERROR("NET-UDP: sealing the copy of a datagram failed: %u", oserr);
        NetPacketDiscard(packets, &packet, "NET-UDP", "a datagram that could not be kept");
        return oserr;
    }
    *payloadOut = packet;
    return OS_EOK;
}

// Handles completion of a datagram accepted by the output engine. Cookie is
// the send-record index. The engine invokes this exactly once per accepted
// datagram. See NetOutputCompletion_t.
static void
__OnSendCompleted(
    _In_ void*    context,
    _In_ uint64_t cookie,
    _In_ oserr_t  status)
{
    NetUdp_t*       udp = context;
    NetUdpSend_t*   send = &udp->Sends[cookie];
    uint32_t        slot = send->Socket;
    uint64_t        callerCookie = send->Cookie;
    NetUdpSocket_t* socket = &udp->Sockets[slot];

    NetSlotFreeListPut(&udp->FreeSends, (uint32_t)cookie);
    udp->SendsInFlight--;
    socket->SendsInFlight--;
    if (status == OS_EOK) {
        udp->Stats.SendsCompleted++;
    } else {
        udp->Stats.SendsFailed++;
    }

    // Update counts before calling back so the handler may send or close.
    if (socket->State == NET_UDP_SOCKET_OPEN) {
        socket->Handlers.SendCompleted(socket->Handlers.Context, callerCookie, status);
        return;
    }
    if (socket->SendsInFlight == 0) {
        NetUdpFreeSocket(udp, slot);
    }
}

// Resolves the target address and port for a send: the peer of a connected
// socket, or the explicit destination for an unconnected socket. Entry is the
// socket's port entry, or NULL if unbound. Broadcast permission is enforced by
// the output engine, which knows the source subnet (see __SendDatagram).
static oserr_t
__GetDestination(
    _In_Opt_ const NetPortEntry_t* entry,
    _In_     const NetAddress_t*   destination,
    _In_     uint16_t              port,
    _Out_    NetAddress_t*         addressOut,
    _Out_    uint16_t*             portOut)
{
    oserr_t oserr;

    if (entry != NULL && entry->Kind == NET_PORT_CONNECTED) {
        if (destination != NULL) {
            return OS_EISCONNECTED;
        }
        *addressOut = entry->Tuple.RemoteAddress;
        *portOut = entry->Tuple.RemotePort;
        return OS_EOK;
    }

    if (destination == NULL) {
        return OS_ENOTCONNECTED;
    }
    oserr = NetUdpCheckIpv4Address(destination);
    if (oserr != OS_EOK) {
        return oserr;
    }
    if (port == 0) {
        return OS_EINVALPARAMS;
    }
    *addressOut = *destination;
    *portOut = port;
    return OS_EOK;
}

// Returns payload length from a packet or from caller spans (already validated
// by NetUdpSocketSendBytes). Returns OS_EOK or a packet-layer error such as
// OS_ENOENT for a released packet.
static oserr_t
__GetPayloadLength(
    _In_  NetUdp_t*              udp,
    _In_  const NetUdpPayload_t* payload,
    _Out_ uint32_t*              lengthOut)
{
    uint32_t length = 0;
    uint32_t i;

    if (payload->Packet != NULL) {
        return NetPacketGetLength(udp->Services.Packets, payload->Packet, lengthOut);
    }
    for (i = 0; i < payload->SpanCount; i++) {
        length += payload->Spans[i].Length;
    }
    *lengthOut = length;
    return OS_EOK;
}

// Submits one datagram from a packet or caller spans to the output engine.
// Interface pins egress to one interface when non-NULL; otherwise the output
// engine chooses the interface.
static oserr_t
__SendDatagram(
    _In_     NetUdp_t*                udp,
    _In_     const NetUdpSocketRef_t* ref,
    _In_Opt_ const NetInterfaceRef_t* interface,
    _In_     const NetAddress_t*      destination,
    _In_     uint16_t                 port,
    _In_     const NetUdpPayload_t*   payload,
    _In_     uint64_t                 cookie,
    _In_     uint64_t                 now)
{
    static const NetAddress_t wildcard = { .Family = NET_FAMILY_IPV4 };
    NetOutputRequest_t        request;
    NetOutputRef_t            requestRef;
    NetPortEntry_t            entry;
    const NetPortEntry_t*     bound = NULL;
    NetUdpSocket_t*           socket;
    NetUdpSend_t*             send;
    NetAddress_t              target;
    uint16_t                  targetPort;
    uint32_t                  length;
    uint32_t                  index;
    oserr_t                   oserr;

    if (udp->State != NET_UDP_STATE_RUNNING) {
        return OS_ENOTCONNECTED;
    }

    socket = NetUdpResolveSocket(udp, ref);
    if (socket == NULL) {
        return OS_ENOENT;
    }
    if (NetPortRefIsValid(&socket->Port)) {
        oserr = NetUdpGetPortEntry(udp, socket, &entry);
        if (oserr != OS_EOK) {
            return oserr;
        }
        bound = &entry;
    }

    // Validate the destination before implicitly binding so an invalid send
    // leaves an unbound socket unchanged.
    oserr = __GetDestination(bound, destination, port, &target, &targetPort);
    if (oserr != OS_EOK) {
        return oserr;
    }
    oserr = __GetPayloadLength(udp, payload, &length);
    if (oserr != OS_EOK) {
        return oserr;
    }

    if (bound == NULL) {
        oserr = NetUdpBindSocket(udp, ref->Slot, &wildcard, 0);
        if (oserr != OS_EOK) {
            return oserr;
        }
        oserr = NetUdpGetPortEntry(udp, socket, &entry);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }

    if (!NetSlotFreeListTake(&udp->FreeSends, &index)) {
        udp->Stats.SendsRefused++;
        return OS_EBUSY;
    }
    send = &udp->Sends[index];
    send->Socket = ref->Slot;
    send->SourcePort = entry.Tuple.LocalPort;
    send->DestinationPort = targetPort;
    send->Cookie = cookie;
    send->Spans = payload->Spans;
    send->SpanCount = payload->SpanCount;

    // A socket with a specific local address always sends from that address.
    // Span-based sends pass NULL for the packet and supply __StashSpans so the
    // engine copies the payload if the datagram must wait.
    memset(&request, 0, sizeof(request));
    request.Target.Destination = target;
    request.Target.HasSource = !NetAddressIsUnspecified(&entry.Tuple.LocalAddress);
    request.Target.Source = entry.Tuple.LocalAddress;
    // Every send follows the SO_BROADCAST setting of the socket, and the output
    // engine rejects a broadcast that it does not allow with OS_EPERMISSIONS
    // (EACCES). A pinned interface only limits the routes the engine may use.
    request.Target.Broadcast = NetUdpGetBroadcastPermission(socket);
    if (interface != NULL) {
        request.Target.HasInterface = true;
        request.Target.Interface = *interface;
    }
    request.Protocol = NET_IP_PROTOCOL_UDP;
    request.Ip.HopLimit = udp->Config.HopLimit;
    request.WriteSegment = __WriteSegment;
    request.WriteSegmentContext = send;
    request.SegmentLength = NET_UDP_HEADER_SIZE + length;
    request.Stash = payload->Packet == NULL ? __StashSpans : NULL;
    request.Account = udp->Config.Account;
    request.Completion = __OnSendCompleted;
    request.CompletionContext = udp;
    request.Cookie = index;

    oserr = NetOutputSubmit(udp->Services.Output, &request, payload->Packet, now, &requestRef);

    // The engine never reads caller spans after NetOutputSubmit returns.
    send->Spans = NULL;
    send->SpanCount = 0;
    if (oserr != OS_EOK) {
        // The output engine does not invoke the completion callback for a
        // rejected request, so free the send record immediately.
        NetSlotFreeListPut(&udp->FreeSends, index);
        udp->Stats.SendsRefused++;
        return oserr;
    }

    // The output engine calls __OnSendCompleted asynchronously exactly once
    // for every accepted request.
    socket->SendsInFlight++;
    udp->SendsInFlight++;
    udp->Stats.SendsAccepted++;
    return OS_EOK;
}

oserr_t
NetUdpSocketSend(
    _In_    NetUdp_t*                udp,
    _In_    const NetUdpSocketRef_t* ref,
    _In_    const NetAddress_t*      destination,
    _In_    uint16_t                 port,
    _InOut_ NetPacketRef_t*          payload,
    _In_    uint64_t                 cookie,
    _In_    uint64_t                 now)
{
    NetUdpPayload_t datagram = { .Packet = payload };

    if (udp == NULL || ref == NULL || payload == NULL || !NetPacketRefIsValid(payload)) {
        return OS_EINVALPARAMS;
    }
    return __SendDatagram(udp, ref, NULL, destination, port, &datagram, cookie, now);
}

// Validates payload spans and submits the datagram. See NetUdpSocketSendBytes
// and NetUdpSocketSendBytesOn.
static oserr_t
__SendBytes(
    _In_     NetUdp_t*                udp,
    _In_     const NetUdpSocketRef_t* ref,
    _In_Opt_ const NetInterfaceRef_t* interface,
    _In_     const NetAddress_t*      destination,
    _In_     uint16_t                 port,
    _In_     const NetUdpSpan_t*      spans,
    _In_     uint32_t                 spanCount,
    _In_     uint64_t                 cookie,
    _In_     uint64_t                 now)
{
    NetUdpPayload_t datagram = { .Spans = spans, .SpanCount = spanCount };
    uint32_t       length = 0;
    uint32_t       i;

    if (udp == NULL || ref == NULL || spanCount > NET_UDP_MAX_SPANS || (spans == NULL && spanCount != 0)) {
        return OS_EINVALPARAMS;
    }

    // Each span is compared with what is left, so the sum cannot wrap.
    for (i = 0; i < spanCount; i++) {
        if (spans[i].Data == NULL && spans[i].Length != 0) {
            return OS_EINVALPARAMS;
        }
        if (spans[i].Length > NET_UDP_MAX_PAYLOAD - length) {
            return OS_EMSGSIZE;
        }
        length += spans[i].Length;
    }
    return __SendDatagram(udp, ref, interface, destination, port, &datagram, cookie, now);
}

oserr_t
NetUdpSocketSendBytes(
    _In_ NetUdp_t*                udp,
    _In_ const NetUdpSocketRef_t* ref,
    _In_ const NetAddress_t*      destination,
    _In_ uint16_t                 port,
    _In_ const NetUdpSpan_t*      spans,
    _In_ uint32_t                 spanCount,
    _In_ uint64_t                 cookie,
    _In_ uint64_t                 now)
{
    return __SendBytes(udp, ref, NULL, destination, port, spans, spanCount, cookie, now);
}

oserr_t
NetUdpSocketSendBytesOn(
    _In_ NetUdp_t*                udp,
    _In_ const NetUdpSocketRef_t* ref,
    _In_ const NetInterfaceRef_t* interface,
    _In_ const NetAddress_t*      destination,
    _In_ uint16_t                 port,
    _In_ const NetUdpSpan_t*      spans,
    _In_ uint32_t                 spanCount,
    _In_ uint64_t                 cookie,
    _In_ uint64_t                 now)
{
    if (interface == NULL || !NetInterfaceRefIsValid(interface)) {
        return OS_EINVALPARAMS;
    }
    return __SendBytes(udp, ref, interface, destination, port, spans, spanCount, cookie, now);
}

