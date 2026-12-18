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
 * Private UDP socket and send records, plus helpers shared by the UDP source files.
 */

#ifndef __NETD_UDP_UDP_PRIVATE_H__
#define __NETD_UDP_UDP_PRIVATE_H__

#include "udp.h"
#include "../ipv4/icmp.h"
#include "../../base/util/slot.h"

// Byte offsets of fields in the UDP header.
#define NET_UDP_OFFSET_SOURCE_PORT      0
#define NET_UDP_OFFSET_DESTINATION_PORT 2
#define NET_UDP_OFFSET_LENGTH           4
#define NET_UDP_OFFSET_CHECKSUM         6

/**
 * @brief Controls whether the UDP module accepts new work. Quiescing moves the
 * module permanently to NET_UDP_STATE_QUIESCED.
 */
enum NetUdpState {
    NET_UDP_STATE_RUNNING = 0,
    NET_UDP_STATE_QUIESCED
};

/**
 * @brief Lifecycle state of a UDP socket slot. Free slots hold no socket.
 * Closing sockets were closed by the caller while datagrams remain in flight
 * in the output engine. Only open sockets resolve from a reference.
 */
enum NetUdpSocketState {
    NET_UDP_SOCKET_FREE = 0,
    NET_UDP_SOCKET_OPEN,
    NET_UDP_SOCKET_CLOSING
};

/**
 * @brief State of one UDP socket. Port is NET_PORT_REF_INVALID while unbound
 * and references its port-table entry once bound. SendsInFlight counts
 * datagrams currently held by the output engine.
 */
typedef struct NetUdpSocket {
    enum NetUdpSocketState State;
    NetUdpHandlers_t       Handlers;
    NetPortRef_t           Port;
    uint32_t               SendsInFlight;
    // Whether the socket may send to broadcast addresses (SO_BROADCAST).
    enum NetUdpBroadcast   Broadcast;
} NetUdpSocket_t;

/**
 * @brief Tracks one datagram in flight in the output engine. Source and
 * destination ports are stored here so __WriteSegment can write the UDP header
 * for each transmit attempt. Socket is the slot index of the sending socket.
 * Spans and SpanCount point to caller memory only during the NetOutputSubmit
 * call in NetUdpSocketSendBytes, and are cleared immediately afterward.
 * NextFree links free records in the free list.
 */
typedef struct NetUdpSend {
    uint32_t            Socket;
    uint16_t            SourcePort;
    uint16_t            DestinationPort;
    uint64_t            Cookie;
    const NetUdpSpan_t* Spans;
    uint32_t            SpanCount;
    uint32_t            NextFree;
} NetUdpSend_t;

/**
 * @brief Payload source for one datagram: either a sealed packet or spans of
 * caller memory. Packet is NULL when using spans.
 */
typedef struct NetUdpPayload {
    NetPacketRef_t*     Packet;
    const NetUdpSpan_t* Spans;
    uint32_t            SpanCount;
} NetUdpPayload_t;

struct NetUdp {
    NetModuleServices_t Services;
    NetUdpConfig_t      Config;
    NetIcmp_t*          Icmp;
    enum NetUdpState    State;
    NetPortTable_t*     Ports;
    // Slot allocation table and its backing array of socket records.
    NetSlotTable_t      Slots;
    NetUdpSocket_t*     Sockets;
    // Pool of MaxSends send records and its free list.
    NetUdpSend_t*       Sends;
    NetSlotFreeList_t   FreeSends;
    // Total datagrams across all sockets currently held by the output engine.
    uint32_t            SendsInFlight;
    NetUdpStats_t       Stats;
};

// Helpers shared by the socket, send and receive source files.
/**
 * @brief Validates that an address is a specified IPv4 address.
 */
oserr_t
NetUdpCheckIpv4Address(
    _In_ const NetAddress_t* address);

/**
 * @brief Releases a packet through this module's packet context.
 */
void
NetUdpReleasePacket(
    _In_    NetUdp_t*       udp,
    _InOut_ NetPacketRef_t* packet,
    _In_    const char*     what);

/**
 * @brief Resolves a reference only while its socket is open.
 */
NetUdpSocket_t*
NetUdpResolveSocket(
    _In_ NetUdp_t*                udp,
    _In_ const NetUdpSocketRef_t* ref);

/**
 * @brief Returns a closed socket slot to the slot table.
 */
void
NetUdpFreeSocket(
    _In_ NetUdp_t* udp,
    _In_ uint32_t  slot);

/**
 * @brief Adds a bound entry for a socket, choosing an ephemeral port if needed.
 */
oserr_t
NetUdpBindSocket(
    _In_ NetUdp_t*           udp,
    _In_ uint32_t            slot,
    _In_ const NetAddress_t* local,
    _In_ uint16_t            port);

/**
 * @brief Reads the port-table entry of a bound socket.
 */
oserr_t
NetUdpGetPortEntry(
    _In_  NetUdp_t*             udp,
    _In_  const NetUdpSocket_t* socket,
    _Out_ NetPortEntry_t*       entryOut);

/**
 * @brief Returns the broadcast permission configured on a socket.
 */
enum NetOutputBroadcast
NetUdpGetBroadcastPermission(
    _In_ const NetUdpSocket_t* socket);

/**
 * @brief Validates and delivers one IPv4 UDP datagram.
 */
void
NetUdpReceive(
    _In_    void*                  context,
    _In_    uint64_t               now,
    _In_    NetPacketContext_t*    packets,
    _InOut_ NetPacketRef_t*        packet,
    _In_    const NetIpv4Header_t* header);

#endif //!__NETD_UDP_UDP_PRIVATE_H__
