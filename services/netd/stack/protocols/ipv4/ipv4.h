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
 * IPv4: checking received packets, handing them to the protocol above, and
 * building the frames of packets that are sent.
 *
 * Receiving. A frame with EtherType IPv4 is checked step by step: the header
 * must be whole, version 4, with a valid length and checksum, and the packet
 * must be addressed to this host on the interface it arrived on. The limited
 * broadcast address 255.255.255.255 counts as an address of every usable
 * interface (RFC 1122 section 3.3.6), so a host that is still learning its
 * address can get replies. So does the directed broadcast of the subnet of
 * an address of the arrival interface, such as 10.0.2.255 for 10.0.2.15/24. The
 * header tells the protocols above if a packet was a broadcast (Delivery).
 * UDP delivers it to a socket, and ICMP answers no echo request to it. A
 * packet that fails a check is counted by reason and dropped. A packet that
 * passes is handed to the handler of its protocol (ICMP and UDP, later TCP).
 * This host does not forward packets, and it does not put fragments together
 * yet, so a fragment is dropped.
 *
 * Sending. The IP output engine (output/output.h) chooses the interface, the
 * source address and the neighbor. This module writes the IPv4 header, and
 * link/ethernet.h puts the Ethernet header in front of it and the payload
 * after it. Options are never sent.
 *
 * The module is a protocol module of the stack (see core/module.h).
 * NetIpv4Add creates it and adds it. Only the stack worker may call these
 * functions.
 */

#ifndef __NETD_IPV4_IPV4_H__
#define __NETD_IPV4_IPV4_H__

#include "../../core/module.h"
#include "../../base/types/ipdefs.h"

// Protocol numbers of the IPv4 header that the stack knows.
#define NET_IP_PROTOCOL_ICMP 1
#define NET_IP_PROTOCOL_TCP  6
#define NET_IP_PROTOCOL_UDP  17

// The most protocols that can register a handler.
#define NET_IPV4_MAX_HANDLERS 4

/**
 * @brief Why a received packet was dropped. Each dropped packet is counted for
 * exactly one reason.
 */
enum NetIpv4Drop {
    // The frame is shorter than its IPv4 header says.
    NET_IPV4_DROP_TRUNCATED = 0,
    NET_IPV4_DROP_VERSION,
    // The header length is below 20 bytes, or the total length is smaller
    // than the header or larger than the frame.
    NET_IPV4_DROP_LENGTH,
    NET_IPV4_DROP_CHECKSUM,
    // A fragment. Putting fragments together is not done yet.
    NET_IPV4_DROP_FRAGMENT,
    // The source is not the address of one host.
    NET_IPV4_DROP_SOURCE,
    // The destination is not an address of this host on the interface the
    // packet arrived on, and no broadcast address of it. Multicast packets
    // end here for now.
    NET_IPV4_DROP_NOT_LOCAL,
    // No handler is registered for the protocol.
    NET_IPV4_DROP_PROTOCOL,
    // The stack failed to read a frame that it holds. This is a fault of the
    // stack itself, whatever the packet looks like, and is logged as an error.
    NET_IPV4_DROP_INTERNAL,
    NET_IPV4_DROP_COUNT
};

/**
 * @brief Whether a received packet was for this host alone or for every host
 * of a link or subnet.
 */
enum NetIpv4Delivery {
    // The destination is an address of the arrival interface.
    NET_IPV4_DELIVERY_UNICAST = 0,
    // The destination is 255.255.255.255, or the directed broadcast of the
    // subnet of an address of the arrival interface.
    NET_IPV4_DELIVERY_BROADCAST
};

/**
 * @brief The checked header of a received packet.
 */
typedef struct NetIpv4Header {
    NetAddress_t         Source;
    // An address of this host on the arrival interface, or a broadcast
    // address (see Delivery).
    NetAddress_t         Destination;
    // The interface the packet arrived on.
    NetInterfaceRef_t    Interface;
    // A broadcast or not. ICMP answers no broadcast.
    enum NetIpv4Delivery Delivery;
    uint8_t              Protocol;
    uint8_t              HopLimit;
    uint8_t              TrafficClass;
    // The bytes after the header, counted from the first byte of the packet.
    // They exclude link padding after the IPv4 packet.
    uint32_t             PayloadOffset;
    uint32_t             PayloadLength;
} NetIpv4Header_t;

/**
 * @brief Called for a checked packet whose protocol has a handler. The handler
 * takes over the packet and must release it or pass the reference on, which
 * clears it. A reference that is still valid when the handler returns is
 * released by this module and counted.
 *
 * @param now Time at which the packet is handled, in monotonic nanoseconds.
 */
typedef void (*NetIpv4Handler_t)(
    _In_    void*                  context,
    _In_    uint64_t               now,
    _In_    NetPacketContext_t*    packets,
    _InOut_ NetPacketRef_t*        packet,
    _In_    const NetIpv4Header_t* header);

/**
 * @brief Counters. Received equals Delivered plus the sum of Dropped.
 */
typedef struct NetIpv4Stats {
    uint64_t Received;
    uint64_t Delivered;
    uint64_t Dropped[NET_IPV4_DROP_COUNT];
    // Packets a handler returned without taking them.
    uint64_t HandlerLeaks;
    uint64_t FramesBuilt;
    uint64_t BuildFailures;
} NetIpv4Stats_t;

typedef struct NetIpv4 NetIpv4_t;

/**
 * @brief Creates the module, adds it to the stack and makes it the frame
 * builder of IPv4 in the output engine.
 *
 * @param services What the stack offers (see NetCoreGetServices).
 * @param ipv4Out  Receives the module, for NetIpv4Register and statistics. The
 *                 stack frees it.
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument, OS_EOOM, the error
 *         of AddModule (for example OS_EEXISTS if IPv4 frames already have a
 *         handler), or OS_EEXISTS if IPv4 already has a builder. After an
 *         error the stack must be destroyed, because it may already hold the
 *         module.
 */
__EXTERN oserr_t
NetIpv4Add(
    _In_  const NetModuleServices_t* services,
    _Out_ NetIpv4_t**                ipv4Out);

/**
 * @brief Registers the handler of a protocol number.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a missing handler, OS_EEXISTS if the
 *         protocol has a handler, or OS_EBUSY if the table is full.
 */
__EXTERN oserr_t
NetIpv4Register(
    _In_ NetIpv4_t*       ipv4,
    _In_ uint8_t          protocol,
    _In_ NetIpv4Handler_t handler,
    _In_ void*            context);

/**
 * @brief Copies out the counters of the module.
 */
__EXTERN void
NetIpv4GetStats(
    _In_  NetIpv4_t*      ipv4,
    _Out_ NetIpv4Stats_t* statsOut);

#endif //!__NETD_IPV4_IPV4_H__
