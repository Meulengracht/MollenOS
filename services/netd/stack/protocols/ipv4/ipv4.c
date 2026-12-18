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
 * IPv4 receive checks and the IPv4 header of sent frames. See ipv4.h.
 */

#include "ipv4.h"
#include "../../base/packet/checksum.h"
#include <ddk/byteorder.h>
#include <ddk/utils.h>
#include <stdlib.h>
#include <string.h>

// Where the fields are in the header, in bytes from its start (RFC 791).
#define __IPV4_OFFSET_VERSION      0
#define __IPV4_OFFSET_SERVICE      1
#define __IPV4_OFFSET_LENGTH       2
#define __IPV4_OFFSET_ID           4
#define __IPV4_OFFSET_FRAGMENT     6
#define __IPV4_OFFSET_TTL          8
#define __IPV4_OFFSET_PROTOCOL     9
#define __IPV4_OFFSET_CHECKSUM     10
#define __IPV4_OFFSET_SOURCE       12
#define __IPV4_OFFSET_DESTINATION  16

// The fragment field holds three flag bits and the fragment offset.
#define __IPV4_FLAG_DONT_FRAGMENT  0x4000
#define __IPV4_FLAG_MORE_FRAGMENTS 0x2000
#define __IPV4_FRAGMENT_OFFSET     0x1FFF

// The total length field has 16 bits.
#define __IPV4_MAX_PACKET_SIZE 65535

typedef struct __Protocol {
    uint8_t          Number;
    NetIpv4Handler_t Handler;
    void*            Context;
} __Protocol_t;

struct NetIpv4 {
    NetModuleServices_t Services;
    __Protocol_t        Protocols[NET_IPV4_MAX_HANDLERS];
    uint32_t            ProtocolCount;
    // The identification of the next packet that is sent.
    uint16_t            NextIdentification;
    NetIpv4Stats_t      Stats;
};

// Tells if the four source address bytes of a header can be the source of a
// packet from the link: the address of one host, and not a loopback address
// (127.0.0.0/8), which never leaves its host.
static bool
__IsValidSource(
    _In_ const uint8_t* bytes)
{
    NetAddress_t source;

    NetAddressFromIpv4(bytes, &source);
    return NetAddressIsUnicast(&source) && !NetAddressIsLoopback(&source);
}

/**
 * Receiving.
 */

// Reads the header of a received frame and checks everything that only needs
// the header itself. On success headerOut holds the fields of the header and
// the range of the payload. Its Interface is left empty, since the header does
// not say where the packet arrived.
// dropOut receives the reason on every failure, and is not written on success.
// Returns OS_EOK, OS_EPROTOCOL for a header that fails a check, or the error
// of the packet layer if the frame could not be read. That last case is a fault
// of the stack. It is logged here and gets the reason NET_IPV4_DROP_INTERNAL.
static oserr_t
__ReadHeader(
    _In_  NetIpv4_t*                 ipv4,
    _In_  const NetPacketRef_t*      packet,
    _In_  const NetEthernetHeader_t* link,
    _Out_ NetIpv4Header_t*           headerOut,
    _Out_ enum NetIpv4Drop*          dropOut)
{
    NetChecksum_t checksum;
    uint8_t       raw[NET_IPV4_MAX_HEADER_SIZE];
    uint32_t      headerSize;
    uint32_t      totalSize;
    uint16_t      fragment;
    oserr_t       oserr;

    if (link->PayloadLength < NET_IPV4_MIN_HEADER_SIZE) {
        *dropOut = NET_IPV4_DROP_TRUNCATED;
        return OS_EPROTOCOL;
    }
    oserr = NetPacketCopyTo(ipv4->Services.Packets, packet, link->PayloadOffset, NET_IPV4_MIN_HEADER_SIZE,
                            raw, NET_IPV4_MAX_HEADER_SIZE);
    if (oserr != OS_EOK) {
        ERROR("NET-IPV4: reading a checked IPv4 header failed: %u", oserr);
        *dropOut = NET_IPV4_DROP_INTERNAL;
        return oserr;
    }

    if ((raw[__IPV4_OFFSET_VERSION] >> 4) != 4) {
        *dropOut = NET_IPV4_DROP_VERSION;
        return OS_EPROTOCOL;
    }
    // The low four bits give the header size in units of four bytes.
    headerSize = (uint32_t)(raw[__IPV4_OFFSET_VERSION] & 0x0F) * 4;
    totalSize = DDKReadBe16(&raw[__IPV4_OFFSET_LENGTH]);
    if (headerSize < NET_IPV4_MIN_HEADER_SIZE || totalSize < headerSize) {
        *dropOut = NET_IPV4_DROP_LENGTH;
        return OS_EPROTOCOL;
    }
    if (totalSize > link->PayloadLength) {
        *dropOut = NET_IPV4_DROP_TRUNCATED;
        return OS_EPROTOCOL;
    }

    // Options are not acted on, but they are part of the checksum.
    if (headerSize > NET_IPV4_MIN_HEADER_SIZE) {
        oserr = NetPacketCopyTo(ipv4->Services.Packets, packet,
                                link->PayloadOffset + NET_IPV4_MIN_HEADER_SIZE,
                                headerSize - NET_IPV4_MIN_HEADER_SIZE, &raw[NET_IPV4_MIN_HEADER_SIZE],
                                NET_IPV4_MAX_HEADER_SIZE - NET_IPV4_MIN_HEADER_SIZE);
        if (oserr != OS_EOK) {
            ERROR("NET-IPV4: reading the options of a checked IPv4 header failed: %u", oserr);
            *dropOut = NET_IPV4_DROP_INTERNAL;
            return oserr;
        }
    }
    NetChecksumInit(&checksum);
    NetChecksumAddBytes(&checksum, raw, headerSize);
    if (!NetChecksumIsValid(&checksum)) {
        *dropOut = NET_IPV4_DROP_CHECKSUM;
        return OS_EPROTOCOL;
    }

    fragment = DDKReadBe16(&raw[__IPV4_OFFSET_FRAGMENT]);
    if ((fragment & (__IPV4_FLAG_MORE_FRAGMENTS | __IPV4_FRAGMENT_OFFSET)) != 0) {
        *dropOut = NET_IPV4_DROP_FRAGMENT;
        return OS_EPROTOCOL;
    }
    if (!__IsValidSource(&raw[__IPV4_OFFSET_SOURCE])) {
        *dropOut = NET_IPV4_DROP_SOURCE;
        return OS_EPROTOCOL;
    }

    memset(headerOut, 0, sizeof(*headerOut));
    NetAddressFromIpv4(&raw[__IPV4_OFFSET_SOURCE], &headerOut->Source);
    NetAddressFromIpv4(&raw[__IPV4_OFFSET_DESTINATION], &headerOut->Destination);
    headerOut->Protocol = raw[__IPV4_OFFSET_PROTOCOL];
    headerOut->HopLimit = raw[__IPV4_OFFSET_TTL];
    headerOut->TrafficClass = raw[__IPV4_OFFSET_SERVICE];
    headerOut->PayloadOffset = link->PayloadOffset + headerSize;
    headerOut->PayloadLength = totalSize - headerSize;
    return OS_EOK;
}

// Tells if a packet is for this host: its destination is assigned to the
// interface the packet arrived on and may be used now, or it is a broadcast
// that the interface takes: the limited broadcast 255.255.255.255, or the
// directed broadcast of the subnet of one of its addresses. The adapter that
// delivered the packet must still be attached. Fills in the arrival interface,
// and the delivery of a broadcast. deliveryOut is only written for a
// broadcast, since the header was zeroed, which is UNICAST.
static bool
__IsForThisHost(
    _In_  NetIpv4_t*            ipv4,
    _In_  uint64_t              now,
    _In_  const NetPacketRef_t* packet,
    _In_  const NetAddress_t*   destination,
    _Out_ NetInterfaceRef_t*    interfaceOut,
    _Out_ enum NetIpv4Delivery* deliveryOut)
{
    NetInterface_t interface;
    oserr_t        oserr;

    // An error is the normal answer for an interface that was removed, that
    // lost the adapter the packet came through, or that is down. A packet that
    // could not be read is logged by NetInterfaceTableGetArrival.
    oserr = NetInterfaceTableGetArrival(ipv4->Services.Interfaces, ipv4->Services.Packets, packet, &interface);
    if (oserr != OS_EOK) {
        return false;
    }
    // The broadcasts are only checked for a destination that is not
    // assigned, so a packet to an address of this host pays nothing for them.
    if (!NetAddressTableIsAssignedTo(ipv4->Services.Addresses, destination, &interface.Self, now)) {
        if (!NetAddressIsLimitedBroadcast(destination) &&
            !NetAddressTableIsDirectedBroadcast(ipv4->Services.Addresses, destination, &interface.Self, now)) {
            return false;
        }
        *deliveryOut = NET_IPV4_DELIVERY_BROADCAST;
    }
    *interfaceOut = interface.Self;
    return true;
}

static const __Protocol_t*
__FindProtocol(
    _In_ const NetIpv4_t* ipv4,
    _In_ uint8_t          number)
{
    uint32_t i;

    for (i = 0; i < ipv4->ProtocolCount; i++) {
        if (ipv4->Protocols[i].Number == number) {
            return &ipv4->Protocols[i];
        }
    }
    return NULL;
}

static void
__Release(
    _In_    NetIpv4_t*      ipv4,
    _InOut_ NetPacketRef_t* packet,
    _In_    const char*     what)
{
    NetPacketDiscard(ipv4->Services.Packets, packet, "NET-IPV4", what);
}

static void
__Drop(
    _In_    NetIpv4_t*       ipv4,
    _InOut_ NetPacketRef_t*  packet,
    _In_    enum NetIpv4Drop reason)
{
    ipv4->Stats.Dropped[reason]++;
    __Release(ipv4, packet, "a dropped IPv4 packet");
}

// Checks one received IPv4 frame and hands it to the handler of its protocol.
// See NetEthernetHandler_t. The packet is always consumed.
static void
__Receive(
    _In_    void*                      context,
    _In_    uint64_t                   now,
    _In_    NetPacketContext_t*        packets,
    _InOut_ NetPacketRef_t*            packet,
    _In_    const NetEthernetHeader_t* header)
{
    NetIpv4_t*          ipv4 = context;
    const __Protocol_t* protocol;
    NetIpv4Header_t     decoded;
    enum NetIpv4Drop    drop;
    uint32_t            totalSize;
    oserr_t             oserr;

    ipv4->Stats.Received++;
    oserr = __ReadHeader(ipv4, packet, header, &decoded, &drop);
    if (oserr != OS_EOK) {
        // __ReadHeader names the reason for every failure.
        __Drop(ipv4, packet, drop);
        return;
    }

    if (!__IsForThisHost(ipv4, now, packet, &decoded.Destination, &decoded.Interface, &decoded.Delivery)) {
        __Drop(ipv4, packet, NET_IPV4_DROP_NOT_LOCAL);
        return;
    }

    protocol = __FindProtocol(ipv4, decoded.Protocol);
    if (protocol == NULL) {
        __Drop(ipv4, packet, NET_IPV4_DROP_PROTOCOL);
        return;
    }

    // The packet has been validated as far as its IPv4 header goes. Its range
    // starts after the link header and ends with the payload, which leaves out
    // any link padding. A failure to record that does not make the packet
    // wrong, so it is still delivered.
    totalSize = decoded.PayloadOffset - header->PayloadOffset + decoded.PayloadLength;
    oserr = NetPacketSetLayer(packets, packet, NET_PACKET_LAYER_NETWORK, header->PayloadOffset, totalSize);
    if (oserr != OS_EOK) {
        ERROR("NET-IPV4: recording the IPv4 range of a packet failed: %u", oserr);
    }

    ipv4->Stats.Delivered++;
    protocol->Handler(protocol->Context, now, packets, packet, &decoded);
    if (NetPacketRefIsValid(packet)) {
        ipv4->Stats.HandlerLeaks++;
        WARNING("NET-IPV4: the handler of protocol %u returned without taking its packet", decoded.Protocol);
        __Release(ipv4, packet, "a packet its handler left behind");
    }
}

/**
 * Sending.
 */

// Writes the IPv4 header of a frame into header, which holds
// NET_IPV4_MIN_HEADER_SIZE bytes. Every frame takes the next identification.
static void
__WriteHeader(
    _In_  NetIpv4_t*                   ipv4,
    _In_  const NetOutputFrameInput_t* input,
    _In_  uint32_t                     payloadLength,
    _Out_ uint8_t*                     header)
{
    NetChecksum_t checksum;
    uint16_t      fragment = 0;

    memset(header, 0, NET_IPV4_MIN_HEADER_SIZE);
    // Version 4, and a header of five units of four bytes.
    header[__IPV4_OFFSET_VERSION] = 0x45;
    header[__IPV4_OFFSET_SERVICE] = input->Ip.TrafficClass;
    DDKWriteBe16(&header[__IPV4_OFFSET_LENGTH], (uint16_t)(NET_IPV4_MIN_HEADER_SIZE + payloadLength));
    DDKWriteBe16(&header[__IPV4_OFFSET_ID], ipv4->NextIdentification++);
    if (input->Ip.Fragmentation == NET_OUTPUT_FRAGMENT_FORBID) {
        fragment = __IPV4_FLAG_DONT_FRAGMENT;
    }
    DDKWriteBe16(&header[__IPV4_OFFSET_FRAGMENT], fragment);
    header[__IPV4_OFFSET_TTL] = input->Ip.HopLimit;
    header[__IPV4_OFFSET_PROTOCOL] = input->Protocol;
    memcpy(&header[__IPV4_OFFSET_SOURCE], input->Choice->Source.Bytes, NET_IPV4_SIZE);
    memcpy(&header[__IPV4_OFFSET_DESTINATION], input->Destination->Bytes, NET_IPV4_SIZE);

    // The checksum field is zero while the header is summed.
    NetChecksumInit(&checksum);
    NetChecksumAddBytes(&checksum, header, NET_IPV4_MIN_HEADER_SIZE);
    DDKWriteBe16(&header[__IPV4_OFFSET_CHECKSUM], NetChecksumFinish(&checksum));
}

// Starts the frame of one IPv4 packet in its adapter slot. See
// NetOutputBuild_t. It appends the Ethernet header, which link/ethernet.c
// writes, and the IPv4 header. The output engine appends the transport
// segment afterwards, and input->SegmentLength is its length.
// Returns OS_EOK, OS_EINVALPARAMS for a frame that is not IPv4 or has no
// neighbor, OS_EMSGSIZE for a segment that does not fit an IPv4 packet,
// OS_EBUFFER for headers that do not fit the frame, or OS_ENOENT if the
// interface is gone.
static oserr_t
__Build(
    _In_    void*                        context,
    _In_    uint64_t                     now,
    _In_    const NetOutputFrameInput_t* input,
    _InOut_ NetFrame_t*                  frame,
    _Out_   uint32_t*                    linkHeaderSizeOut)
{
    NetIpv4_t*     ipv4 = context;
    NetInterface_t interface;
    uint8_t        header[NET_IPV4_MIN_HEADER_SIZE];
    oserr_t        oserr;

    if (input->Destination->Family != NET_FAMILY_IPV4 || input->Choice->Source.Family != NET_FAMILY_IPV4 ||
        !input->Choice->HasNeighbor) {
        ipv4->Stats.BuildFailures++;
        return OS_EINVALPARAMS;
    }
    if (input->SegmentLength > __IPV4_MAX_PACKET_SIZE - NET_IPV4_MIN_HEADER_SIZE) {
        ipv4->Stats.BuildFailures++;
        return OS_EMSGSIZE;
    }

    // The link address of the sender is the one of the interface.
    oserr = NetInterfaceTableGet(ipv4->Services.Interfaces, &input->Choice->Path.Interface, &interface);
    if (oserr != OS_EOK) {
        ipv4->Stats.BuildFailures++;
        return oserr;
    }

    oserr = NetEthernetAppendHeader(
        frame,
        input->Choice->Neighbor.LinkAddress,
        interface.Config.Mac,
        NET_ETHERTYPE_IPV4
    );
    if (oserr != OS_EOK) {
        ipv4->Stats.BuildFailures++;
        return oserr;
    }

    __WriteHeader(ipv4, input, input->SegmentLength, header);
    oserr = NetFrameAppend(frame, header, sizeof(header));
    if (oserr != OS_EOK) {
        ipv4->Stats.BuildFailures++;
        return oserr;
    }

    *linkHeaderSizeOut = NET_ETHERNET_HEADER_SIZE;
    ipv4->Stats.FramesBuilt++;
    return OS_EOK;
}

/**
 * Lifetime of the module.
 */

static void
__Destroy(
    _In_ void* context)
{
    free(context);
}

oserr_t
NetIpv4Add(
    _In_  const NetModuleServices_t* services,
    _Out_ NetIpv4_t**                ipv4Out)
{
    static const uint16_t etherTypes[] = { NET_ETHERTYPE_IPV4 };
    NetModule_t           module;
    NetIpv4_t*            ipv4;
    oserr_t               oserr;

    if (services == NULL || ipv4Out == NULL) {
        return OS_EINVALPARAMS;
    }

    ipv4 = calloc(1, sizeof(NetIpv4_t));
    if (ipv4 == NULL) {
        ERROR("NET-IPV4: failed to allocate the IPv4 module");
        return OS_EOOM;
    }
    ipv4->Services = *services;

    // The module holds nothing between two packets, so it needs no part in the
    // shutdown.
    memset(&module, 0, sizeof(module));
    module.Name = "ipv4";
    module.Context = ipv4;
    module.EtherTypes = etherTypes;
    module.EtherTypeCount = 1;
    module.Receive = __Receive;
    module.Destroy = __Destroy;
    oserr = services->AddModule(services->CoreContext, &module, NULL);
    if (oserr != OS_EOK) {
        // A refused module was not touched by the stack, so it is freed here.
        ERROR("NET-IPV4: adding the IPv4 module to the stack failed: %u", oserr);
        __Destroy(ipv4);
        return oserr;
    }

    // From here on the stack frees the module. A failure below is reported,
    // and the module stays with the stack.
    oserr = NetOutputSetBuilder(services->Output, NET_FAMILY_IPV4, __Build, ipv4);
    if (oserr != OS_EOK) {
        ERROR("NET-IPV4: setting the IPv4 frame builder failed: %u", oserr);
        return oserr;
    }
    *ipv4Out = ipv4;
    return OS_EOK;
}

oserr_t
NetIpv4Register(
    _In_ NetIpv4_t*       ipv4,
    _In_ uint8_t          protocol,
    _In_ NetIpv4Handler_t handler,
    _In_ void*            context)
{
    if (ipv4 == NULL || handler == NULL) {
        return OS_EINVALPARAMS;
    }
    if (__FindProtocol(ipv4, protocol) != NULL) {
        return OS_EEXISTS;
    }
    if (ipv4->ProtocolCount == NET_IPV4_MAX_HANDLERS) {
        return OS_EBUSY;
    }
    ipv4->Protocols[ipv4->ProtocolCount++] = (__Protocol_t) {
        .Number = protocol, .Handler = handler, .Context = context
    };
    return OS_EOK;
}

void
NetIpv4GetStats(
    _In_  NetIpv4_t*      ipv4,
    _Out_ NetIpv4Stats_t* statsOut)
{
    *statsOut = ipv4->Stats;
}
