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
 * UDP validation and delivery of received datagrams.
 */

#include "udp-private.h"
#include "../../base/packet/checksum.h"
#include <ddk/byteorder.h>
#include <ddk/utils.h>
#include <string.h>

/**
 * Receiving.
 */

// Verifies the UDP checksum over pseudo-header, header, and payload. A zero
// checksum field means the sender omitted the checksum. Uses the adapter's
// receive checksum result when available (verified as-is, or narrowed from a
// complete frame sum) and sums in software otherwise. Returns OS_EOK for a
// valid checksum, OS_EPROTOCOL for a mismatch, or a logged packet-layer error.
static oserr_t
__CheckChecksum(
    _In_ NetUdp_t*              udp,
    _In_ const NetPacketRef_t*  packet,
    _In_ const NetIpv4Header_t* header,
    _In_ uint32_t               udpLength,
    _In_ uint16_t               field)
{
    NetPacketContext_t*          packets = udp->Services.Packets;
    NetPacketMetadata_t          metadata;
    const NetPacketLayerRange_t* network;
    NetChecksum_t                checksum;
    bool                         adapterSum;
    oserr_t                      oserr;

    if (field == 0) {
        return OS_EOK;
    }

    oserr = NetPacketGetMetadata(packets, packet, &metadata);
    if (oserr != OS_EOK) {
        ERROR("NET-UDP: reading the metadata of a datagram failed: %u", oserr);
        return oserr;
    }
    if ((metadata.ReceiveChecksum.Flags & NET_RECEIVE_CHECKSUM_VERIFIED) != 0) {
        return OS_EOK;
    }

    // The adapter's sum starts after the link header, where the IPv4 range
    // starts. IPv4 records that range before it hands a packet on. The sum is
    // narrowed to the datagram.
    network = &metadata.Layers[NET_PACKET_LAYER_NETWORK];
    adapterSum = (metadata.ReceiveChecksum.Flags & NET_RECEIVE_CHECKSUM_COMPLETE) != 0;
    if (adapterSum) {
        oserr = NetChecksumInitFromReceive(packets, packet, metadata.ReceiveChecksum.Sum, network->Offset,
                                           header->PayloadOffset, udpLength, &checksum);
        if (oserr != OS_EOK) {
            ERROR("NET-UDP: narrowing the adapter's sum to a datagram failed: %u", oserr);
            return oserr;
        }
    } else {
        NetChecksumInit(&checksum);
    }

    // The pseudo-header can only be added while no odd byte is pending. The
    // narrowed sum of the adapter leaves none, so it goes in after that sum,
    // but before the bytes of a datagram of odd length.
    oserr = NetChecksumAddPseudoIpv4(&checksum, header->Source.Bytes, header->Destination.Bytes,
                                     NET_IP_PROTOCOL_UDP, udpLength);
    if (oserr != OS_EOK) {
        ERROR("NET-UDP: summing the pseudo-header of a datagram failed: %u", oserr);
        return oserr;
    }
    if (!adapterSum) {
        oserr = NetChecksumAddPacket(packets, packet, header->PayloadOffset, udpLength, &checksum);
        if (oserr != OS_EOK) {
            ERROR("NET-UDP: summing a datagram failed: %u", oserr);
            return oserr;
        }
    }
    return NetChecksumIsValid(&checksum) ? OS_EOK : OS_EPROTOCOL;
}

static void
__Drop(
    _In_    NetUdp_t*       udp,
    _InOut_ NetPacketRef_t* packet,
    _In_    enum NetUdpDrop reason)
{
    udp->Stats.Dropped[reason]++;
    NetUdpReleasePacket(udp, packet, "a dropped datagram");
}

// Sends an ICMP port unreachable error for a datagram targeting an unbound
// port. The ICMP module counts suppressed errors by reason.
static void
__SendPortUnreachable(
    _In_ NetUdp_t*              udp,
    _In_ uint64_t               now,
    _In_ const NetPacketRef_t*  packet,
    _In_ const NetIpv4Header_t* header)
{
    oserr_t oserr;

    oserr = NetIcmpSendUnreachable(udp->Icmp, now, packet, header, NET_ICMP_UNREACHABLE_PORT);
    if (oserr == OS_EINVALPARAMS) {
        ERROR("NET-UDP: the ICMP module refused the datagram of a port unreachable");
    }
}

// Handles one received datagram. See NetIpv4Handler_t. Always releases packet
// and hands the payload slice to the matching socket.
void
NetUdpReceive(
    _In_    void*                  context,
    _In_    uint64_t               now,
    _In_    NetPacketContext_t*    packets,
    _InOut_ NetPacketRef_t*        packet,
    _In_    const NetIpv4Header_t* header)
{
    NetUdp_t*        udp = context;
    NetUdpDatagram_t datagram;
    NetPortTuple_t   received;
    NetPortEntry_t   entry;
    NetPacketRef_t   payload = NET_PACKET_REF_INVALID;
    NetUdpSocket_t*  socket;
    uint8_t          raw[NET_UDP_HEADER_SIZE];
    uint32_t         udpLength;
    oserr_t          oserr;

    udp->Stats.Received++;
    if (header->PayloadLength < NET_UDP_HEADER_SIZE) {
        __Drop(udp, packet, NET_UDP_DROP_LENGTH);
        return;
    }
    oserr = NetPacketCopyTo(packets, packet, header->PayloadOffset, sizeof(raw), raw, sizeof(raw));
    if (oserr != OS_EOK) {
        ERROR("NET-UDP: reading the header of a checked datagram failed: %u", oserr);
        __Drop(udp, packet, NET_UDP_DROP_INTERNAL);
        return;
    }

    // Ignore any trailing IPv4 bytes beyond the length recorded in the UDP
    // header.
    udpLength = DDKReadBe16(&raw[NET_UDP_OFFSET_LENGTH]);
    if (udpLength < NET_UDP_HEADER_SIZE || udpLength > header->PayloadLength) {
        __Drop(udp, packet, NET_UDP_DROP_LENGTH);
        return;
    }

    oserr = __CheckChecksum(udp, packet, header, udpLength, DDKReadBe16(&raw[NET_UDP_OFFSET_CHECKSUM]));
    if (oserr != OS_EOK) {
        __Drop(udp, packet, oserr == OS_EPROTOCOL ? NET_UDP_DROP_CHECKSUM : NET_UDP_DROP_INTERNAL);
        return;
    }

    memset(&received, 0, sizeof(received));
    received.LocalAddress = header->Destination;
    received.LocalPort = DDKReadBe16(&raw[NET_UDP_OFFSET_DESTINATION_PORT]);
    received.RemoteAddress = header->Source;
    received.RemotePort = DDKReadBe16(&raw[NET_UDP_OFFSET_SOURCE_PORT]);
    oserr = NetPortTableLookup(udp->Ports, &received, &entry);
    if (oserr == OS_ENOENT) {
        __SendPortUnreachable(udp, now, packet, header);
        __Drop(udp, packet, NET_UDP_DROP_NO_SOCKET);
        return;
    }
    if (oserr != OS_EOK) {
        ERROR("NET-UDP: looking up the socket of a datagram failed: %u", oserr);
        __Drop(udp, packet, NET_UDP_DROP_INTERNAL);
        return;
    }

    // A socket leaves the port table when it closes, so every entry names an
    // open socket.
    socket = &udp->Sockets[entry.SocketKey];

    oserr = NetPacketCloneRange(packets, packet, header->PayloadOffset + NET_UDP_HEADER_SIZE,
                                udpLength - NET_UDP_HEADER_SIZE, &payload);
    if (oserr != OS_EOK) {
        // OS_EBUSY is normal while the packet layer has no descriptor.
        __Drop(udp, packet, NET_UDP_DROP_NO_BUFFERS);
        return;
    }
    NetUdpReleasePacket(udp, packet, "a delivered datagram");

    datagram.Source = header->Source;
    datagram.SourcePort = received.RemotePort;
    datagram.Destination = header->Destination;
    datagram.DestinationPort = received.LocalPort;
    datagram.Interface = header->Interface;
    udp->Stats.Delivered++;
    socket->Handlers.Receive(socket->Handlers.Context, now, packets, &payload, &datagram);
    if (NetPacketRefIsValid(&payload)) {
        udp->Stats.ReceiveLeaks++;
        WARNING("NET-UDP: a socket returned without taking its datagram");
        NetUdpReleasePacket(udp, &payload, "a datagram its socket left behind");
    }
}

