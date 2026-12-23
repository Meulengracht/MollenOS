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

// Appends the payload of a datagram to its frame, either from the sealed packet
// or from the memory spans of the caller.
static oserr_t
__WritePayload(
    _In_    const NetUdpPayload_t* payload,
    _In_    NetPacketContext_t*    packets,
    _In_    uint32_t               length,
    _InOut_ NetFrame_t*            frame)
{
    uint32_t i;
    oserr_t  oserr;

    if (payload->Packet != NULL) {
        return NetFrameAppendPacket(packets, frame, payload->Packet, 0, length);
    }

    for (i = 0; i < payload->SpanCount; i++) {
        if (payload->Spans[i].Length == 0) {
            continue;
        }
        oserr = NetFrameAppend(frame, payload->Spans[i].Data, payload->Spans[i].Length);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }
    return OS_EOK;
}

// Appends the UDP header and payload to a transmit frame. The checksum field
// is preloaded with the folded pseudo-header sum for the chosen source and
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

    oserr = __WritePayload(send->Payload, packets, input->SegmentLength - NET_UDP_HEADER_SIZE, frame);
    if (oserr != OS_EOK) {
        ERROR("NET-UDP: writing the payload of a datagram failed: %u", oserr);
        return oserr;
    }
    return OS_EOK;
}

// The completion cookie of a datagram: the socket slot in the low half, and the
// low 32 bits of the generation of the socket in the high half. A slot would
// have to be used 2^32 times while one datagram is under way before an old
// cookie could match a new socket.
static uint64_t
__MakeCookie(
    _In_ const NetUdpSocketRef_t* ref)
{
    return (ref->Generation << 32) | ref->Slot;
}

// Finds the socket that a datagram was sent from, or NULL if it was closed
// since. Its slot may have a new socket by now, which has another generation.
static NetUdpSocket_t*
__FindSender(
    _In_ NetUdp_t* udp,
    _In_ uint64_t  cookie)
{
    uint32_t slot = (uint32_t)cookie;
    uint32_t generation = (uint32_t)(cookie >> 32);

    if (!NetSlotTableIsUsed(&udp->Slots, slot) || (uint32_t)udp->Slots.Status[slot].Generation != generation) {
        return NULL;
    }
    return &udp->Sockets[slot];
}

// Reports the end of a datagram that NetOutputSend took. It runs exactly once
// for each of them, and it can run inside the send of another datagram. See
// NetOutputPacketCompletion_t.
static void
__OnSendCompleted(
    _In_ void*    context,
    _In_ uint64_t cookie,
    _In_ oserr_t  status)
{
    NetUdp_t*       udp = context;
    NetUdpSocket_t* socket = __FindSender(udp, cookie);

    udp->SendsInFlight--;
    if (status == OS_EOK) {
        udp->Stats.SendsCompleted++;
    } else {
        udp->Stats.SendsFailed++;
    }

    if (socket != NULL) {
        socket->Handlers.SendCompleted(socket->Handlers.Context, status);
    }

    // A datagram of a closed socket held its place until now as well, so every
    // end is reported.
    if (udp->RoomFunction != NULL) {
        udp->RoomFunction(udp->RoomContext);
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

// Sends one datagram from a packet or caller spans through the output engine,
// which reads both only during this call. A datagram that waits for the link
// address of its next hop is accepted like one that has left.
// Interface pins egress to one interface when non-NULL; otherwise the output
// engine chooses the interface. UnspecifiedSource is passed on to the output
// engine, which checks if the datagram may leave from 0.0.0.0.
static oserr_t
__SendDatagram(
    _In_     NetUdp_t*                       udp,
    _In_     const NetUdpSocketRef_t*        ref,
    _In_Opt_ const NetInterfaceRef_t*        interface,
    _In_     enum NetOutputUnspecifiedSource unspecifiedSource,
    _In_     const NetAddress_t*             destination,
    _In_     uint16_t                        port,
    _In_     const NetUdpPayload_t*          payload,
    _In_     uint64_t                        now)
{
    static const NetAddress_t wildcard = { .Family = NET_FAMILY_IPV4 };
    NetOutputPacket_t         packet;
    NetPortEntry_t            entry;
    const NetPortEntry_t*     bound = NULL;
    NetUdpSocket_t*           socket;
    NetUdpSend_t              send;
    NetAddress_t              target;
    uint16_t                  targetPort;
    uint32_t                  length;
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

    send.SourcePort = entry.Tuple.LocalPort;
    send.DestinationPort = targetPort;
    send.Payload = payload;

    // A socket with a specific local address always sends from that address.
    memset(&packet, 0, sizeof(packet));
    packet.Target.Destination = target;
    packet.Target.HasSource = !NetAddressIsUnspecified(&entry.Tuple.LocalAddress);
    packet.Target.Source = entry.Tuple.LocalAddress;
    packet.Target.UnspecifiedSource = unspecifiedSource;
    // Every send follows the SO_BROADCAST setting of the socket, and the output
    // engine rejects a broadcast that it does not allow with OS_EPERMISSIONS
    // (EACCES). A pinned interface only limits the routes the engine may use.
    packet.Target.Broadcast = NetUdpGetBroadcastPermission(socket);
    if (interface != NULL) {
        packet.Target.HasInterface = true;
        packet.Target.Interface = *interface;
    }
    packet.Protocol = NET_IP_PROTOCOL_UDP;
    packet.Ip.HopLimit = udp->Config.HopLimit;
    packet.WriteSegment = __WriteSegment;
    packet.WriteSegmentContext = &send;
    packet.SegmentLength = NET_UDP_HEADER_SIZE + length;
    packet.Sender = NET_FRAME_SENDER_UDP;
    packet.Completion.Function = __OnSendCompleted;
    packet.Completion.Context = udp;
    packet.Completion.Cookie = __MakeCookie(ref);

    oserr = NetOutputSend(udp->Services.Output, &packet, now);
    if (oserr != OS_EOK && oserr != OS_EINPROGRESS) {
        // Nothing was kept, and no completion follows.
        udp->Stats.SendsRefused++;
        return oserr;
    }

    // The completion of this datagram comes later. The send may have run the
    // completion of an older one, whose place it took. That one was counted by
    // its own send, so the count never passes zero.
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
    _In_    uint64_t                 now)
{
    NetUdpPayload_t datagram = { .Packet = payload };
    oserr_t         oserr;

    if (udp == NULL || ref == NULL || payload == NULL || !NetPacketRefIsValid(payload)) {
        return OS_EINVALPARAMS;
    }
    oserr = __SendDatagram(udp, ref, NULL, NET_OUTPUT_UNSPECIFIED_SOURCE_FALLBACK, destination, port, &datagram,
                           now);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // The frame has its own copy of the bytes.
    NetUdpReleasePacket(udp, payload, "the payload of a sent datagram");
    return OS_EOK;
}

// Validates payload spans and sends the datagram. See NetUdpSocketSendBytes
// and NetUdpSocketSendBytesOn.
static oserr_t
__SendBytes(
    _In_     NetUdp_t*                       udp,
    _In_     const NetUdpSocketRef_t*        ref,
    _In_Opt_ const NetInterfaceRef_t*        interface,
    _In_     enum NetOutputUnspecifiedSource unspecifiedSource,
    _In_     const NetAddress_t*             destination,
    _In_     uint16_t                        port,
    _In_     const NetUdpSpan_t*             spans,
    _In_     uint32_t                        spanCount,
    _In_     uint64_t                        now)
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
    return __SendDatagram(udp, ref, interface, unspecifiedSource, destination, port, &datagram, now);
}

oserr_t
NetUdpSocketSendBytes(
    _In_ NetUdp_t*                udp,
    _In_ const NetUdpSocketRef_t* ref,
    _In_ const NetAddress_t*      destination,
    _In_ uint16_t                 port,
    _In_ const NetUdpSpan_t*      spans,
    _In_ uint32_t                 spanCount,
    _In_ uint64_t                 now)
{
    return __SendBytes(udp, ref, NULL, NET_OUTPUT_UNSPECIFIED_SOURCE_FALLBACK, destination, port, spans, spanCount,
                       now);
}

oserr_t
NetUdpSocketSendBytesOn(
    _In_ NetUdp_t*                       udp,
    _In_ const NetUdpSocketRef_t*        ref,
    _In_ const NetInterfaceRef_t*        interface,
    _In_ enum NetOutputUnspecifiedSource unspecifiedSource,
    _In_ const NetAddress_t*             destination,
    _In_ uint16_t                        port,
    _In_ const NetUdpSpan_t*             spans,
    _In_ uint32_t                        spanCount,
    _In_ uint64_t                        now)
{
    if (interface == NULL || !NetInterfaceRefIsValid(interface)) {
        return OS_EINVALPARAMS;
    }
    return __SendBytes(udp, ref, interface, unspecifiedSource, destination, port, spans, spanCount, now);
}

