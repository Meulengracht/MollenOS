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
 * UDP over IPv4 (RFC 768).
 *
 * The module holds the UDP sockets of the stack. A UDP socket here stores the
 * protocol state: its local port, peer address, and callback handlers. The
 * application side lives in sockets/. Other parts of netd that run on the
 * stack worker call these functions directly. Each socket is identified by a
 * slot and generation, so references to closed sockets are rejected.
 *
 * Ports: Local and remote addresses and ports live in a port table
 * (transport/ports.h), which enforces conflict rules and allocates ephemeral
 * ports. Bound sockets have a BOUND entry, and connected sockets have a
 * CONNECTED entry. A socket that sends before binding is implicitly bound to
 * 0.0.0.0 and an ephemeral port, matching POSIX.
 *
 * Receiving: IPv4 delivers every datagram for protocol 17. The module checks
 * the length field (at least the 8 header bytes and at most the IPv4 payload
 * length, ignoring trailing IPv4 bytes) and the checksum. A zero checksum
 * field means the sender omitted the checksum, which IPv4 allows. The
 * adapter's checksum result is used when available. The port table then locates
 * the socket and passes the payload to its Receive callback. Datagrams for
 * unbound ports receive an ICMP port unreachable reply, subject to ICMP rules
 * and rate limits.
 *
 * Sending: Datagrams go to the output engine (output/output.h), which chooses
 * the route and source address and writes the IPv4 header. This module writes
 * the UDP header into the frame and requests checksum calculation. Payloads
 * come either from a sealed packet (NetUdpSocketSend) or from caller memory
 * spans (NetUdpSocketSendBytes), such as a socket pipe. Spans are copied
 * directly into the transmit frame if the output engine can send immediately.
 * If the datagram must wait, the spans are copied into a packet before the call
 * returns, so caller memory is never read afterward. Drivers without checksum
 * offload get the checksum computed in software by netd (see
 * NetFrameSetChecksum). Datagrams exceeding the path MTU are rejected by the
 * output engine with OS_EMSGSIZE. UDP does not fragment. A socket with a
 * specific local address, bound or connected, always sends from that address.
 *
 * Broadcast: A socket bound to 0.0.0.0 receives IPv4 broadcasts addressed to
 * its port, including both 255.255.255.255 and directed subnet broadcasts for
 * any address assigned to the arrival interface. Sending a broadcast requires
 * permission, which is granted by enabling broadcast on the socket with
 * NetUdpSocketSetBroadcast (SO_BROADCAST). The output engine checks the source
 * address subnet to detect broadcasts and returns OS_EPERMISSIONS (EACCES) if
 * broadcast is disabled. Connecting to a broadcast address requires the same
 * permission. A send can be pinned to one interface with
 * NetUdpSocketSendBytesOn. On an interface without an address, a pinned
 * limited broadcast from a socket bound to 0.0.0.0 uses 0.0.0.0 as its source
 * address, as RFC 1122 (3.2.1.3) allows for a host that is still learning its
 * own address.
 *
 * Closing: Closing a socket removes its port table entry immediately, so no
 * further datagrams are delivered to it. If datagrams remain in flight in the
 * output engine, the socket record stays allocated until the final completion
 * callback returns. Completions for a closing socket are not forwarded to the
 * caller because its handler context may already be freed.
 *
 * This is a protocol module of the stack (see core/module.h). Only the stack
 * worker may call these functions, and socket callbacks run on the worker and
 * must not block.
 */

#ifndef __NETD_UDP_UDP_H__
#define __NETD_UDP_UDP_H__

#include "../../core/module.h"
#include "../transport/ports.h"

typedef struct NetIpv4 NetIpv4_t;
typedef struct NetIcmp NetIcmp_t;

// The UDP header: source port, destination port, length and checksum.
#define NET_UDP_HEADER_SIZE 8

// Maximum number of memory spans accepted by NetUdpSocketSendBytes. Two spans
// cover a datagram that wraps around the end of a ring buffer.
#define NET_UDP_MAX_SPANS 2

// The largest payload of a datagram: the 16 bits of the length field, minus
// the header. The MTU of the path is the lower limit in practice, since
// nothing is fragmented.
#define NET_UDP_MAX_PAYLOAD (UINT16_MAX - NET_UDP_HEADER_SIZE)

/**
 * @brief Identifies one UDP socket. The generation changes when the slot gets a
 * new socket, so a reference to a closed socket is refused. A zero generation
 * is invalid.
 */
typedef struct NetUdpSocketRef {
    uint32_t Slot;
    uint64_t Generation;
} NetUdpSocketRef_t;

/**
 * @brief One piece of the payload of NetUdpSocketSendBytes: Length bytes at
 * Data, in the memory of the caller. Data may be NULL when Length is zero.
 */
typedef struct NetUdpSpan {
    const void* Data;
    uint32_t    Length;
} NetUdpSpan_t;

/**
 * @brief Where a received datagram came from and how it arrived.
 */
typedef struct NetUdpDatagram {
    NetAddress_t      Source;
    uint16_t          SourcePort;
    // Destination IPv4 address: an address assigned to this host, a directed
    // subnet broadcast of the arrival interface, or the limited broadcast
    // address 255.255.255.255.
    NetAddress_t      Destination;
    uint16_t          DestinationPort;
    // The interface the datagram arrived on.
    NetInterfaceRef_t Interface;
} NetUdpDatagram_t;

/**
 * @brief Delivers a received datagram to its socket. Payload holds only the
 * bytes after the UDP header. It is a view into the received frame, so the
 * adapter receive buffer stays in use until payload is released. Callers that
 * queue datagrams should copy the bytes (NetPacketCopyRange) and release
 * payload promptly.
 *
 * The callback must either release payload or pass the reference on, which
 * clears it. If payload is still valid on return, the module releases it and
 * increments ReceiveLeaks.
 *
 * @param now Time when the datagram is handled, in monotonic nanoseconds.
 */
typedef void (*NetUdpReceive_t)(
    _In_    void*                   context,
    _In_    uint64_t                now,
    _In_    NetPacketContext_t*     packets,
    _InOut_ NetPacketRef_t*         payload,
    _In_    const NetUdpDatagram_t* datagram);

/**
 * @brief Called once when a datagram accepted by NetUdpSocketSend finishes.
 * A status of OS_EOK means the adapter finished reading the frame, not that
 * the peer received it. The callback may submit another send.
 *
 * @param cookie Value passed to NetUdpSocketSend.
 */
typedef void (*NetUdpSendCompleted_t)(
    _In_ void*    context,
    _In_ uint64_t cookie,
    _In_ oserr_t  status);

/**
 * @brief Callbacks invoked for a UDP socket. Both Receive and SendCompleted
 * are required and receive Context.
 */
typedef struct NetUdpHandlers {
    void*                 Context;
    NetUdpReceive_t       Receive;
    NetUdpSendCompleted_t SendCompleted;
} NetUdpHandlers_t;

/**
 * @brief Why a received datagram was dropped. Each dropped datagram is counted
 * for exactly one reason.
 */
enum NetUdpDrop {
    // Shorter than the UDP header, or a length field below 8 or beyond the
    // IPv4 payload.
    NET_UDP_DROP_LENGTH = 0,
    NET_UDP_DROP_CHECKSUM,
    // No socket has the destination port. ICMP port unreachable may follow.
    NET_UDP_DROP_NO_SOCKET,
    // The packet layer had no descriptor for the payload.
    NET_UDP_DROP_NO_BUFFERS,
    // The stack failed to read a datagram that it holds. This is a fault of
    // the stack itself, whatever the datagram looks like, and is logged as an
    // error.
    NET_UDP_DROP_INTERNAL,
    NET_UDP_DROP_COUNT
};

/**
 * @brief Whether a socket may send to a broadcast address (SO_BROADCAST).
 */
enum NetUdpBroadcast {
    NET_UDP_BROADCAST_DENIED = 0,
    NET_UDP_BROADCAST_ALLOWED
};

/**
 * @brief Settings of the module.
 */
typedef struct NetUdpConfig {
    // The most sockets that can exist at once, closing ones included. Each
    // socket has at most one entry in the port table, so this is also the
    // size of the port table. Must be nonzero.
    uint32_t MaxSockets;
    // The most datagrams that wait in the output engine at once, for all
    // sockets together. Must be nonzero.
    uint32_t MaxSends;
    // Ephemeral port range for the port table. Ephemeral ports draw random
    // starting points from NetModuleServices_t.Random. See NetPortConfig_t for
    // the range rules.
    uint16_t EphemeralFirst;
    uint16_t EphemeralLast;
    // The account of the output engine that the datagrams are charged to (see
    // NetOutputRequest_t).
    uint64_t Account;
    // The time to live of the datagrams. Must be nonzero.
    uint8_t  HopLimit;
} NetUdpConfig_t;

/**
 * @brief Counters. Received counts every datagram IPv4 handed over, and equals
 * Delivered plus the sum of Dropped. SendsAccepted counts the datagrams the
 * output engine took, and each of those ends in SendsCompleted or SendsFailed.
 * Sockets and SendsInFlight are the numbers at the time of the call.
 */
typedef struct NetUdpStats {
    uint64_t Received;
    uint64_t Delivered;
    uint64_t Dropped[NET_UDP_DROP_COUNT];
    // Payloads that a Receive function returned without taking them.
    uint64_t ReceiveLeaks;
    uint64_t SendsAccepted;
    // Datagrams that passed the checks of NetUdpSocketSend but were not
    // taken: no send record was free, or the output engine refused them.
    uint64_t SendsRefused;
    uint64_t SendsCompleted;
    uint64_t SendsFailed;
    uint32_t Sockets;
    uint32_t SendsInFlight;
} NetUdpStats_t;

typedef struct NetUdp NetUdp_t;

/**
 * @brief Creates the module, adds it to the stack and registers it for UDP with
 * the IPv4 module.
 *
 * @param services What the stack offers (see NetCoreGetServices).
 * @param ipv4     The IPv4 module that hands over the datagrams.
 * @param icmp     The ICMP module that sends port unreachable.
 * @param config   Settings. The module keeps a copy.
 * @param udpOut   Receives the module. The stack frees it.
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument or a setting out of
 *         its range, OS_EOOM, the error of AddModule, or OS_EEXISTS if UDP
 *         already has a handler. After an error the stack must be destroyed,
 *         because it may already hold the module.
 */
__EXTERN oserr_t
NetUdpAdd(
    _In_  const NetModuleServices_t* services,
    _In_  NetIpv4_t*                 ipv4,
    _In_  NetIcmp_t*                 icmp,
    _In_  const NetUdpConfig_t*      config,
    _Out_ NetUdp_t**                 udpOut);

/**
 * @brief Opens a socket. It is not bound and not connected.
 *
 * @param handlers The functions of the socket. The module keeps a copy.
 * @param refOut   Receives the reference of the socket.
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument or handler,
 *         OS_ENOTCONNECTED after the module was quiesced, or OS_EBUSY if
 *         MaxSockets sockets exist.
 */
__EXTERN oserr_t
NetUdpSocketOpen(
    _In_  NetUdp_t*               udp,
    _In_  const NetUdpHandlers_t* handlers,
    _Out_ NetUdpSocketRef_t*      refOut);

/**
 * @brief Binds a socket to a local address and port.
 *
 * @param local The wildcard 0.0.0.0, or an IPv4 address assigned to an
 *              interface of this host.
 * @param port  The local port, or 0 for an ephemeral port.
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument, a malformed address
 *         or a socket that is already bound, OS_EAFNOSUPPORT for a non-IPv4
 *         address, OS_ENOENT for a stale reference, OS_EADDRNOTAVAIL for an
 *         address not assigned to this host, OS_ENOTCONNECTED after quiesce,
 *         or an error from NetPortTableAdd: OS_EADDRINUSE if the port or all
 *         ephemeral ports are in use, or OS_EBUSY if the port table is full.
 */
__EXTERN oserr_t
NetUdpSocketBind(
    _In_ NetUdp_t*                udp,
    _In_ const NetUdpSocketRef_t* ref,
    _In_ const NetAddress_t*      local,
    _In_ uint16_t                 port);

/**
 * @brief Connects a socket to a peer. From then on it sends to the peer
 * without a destination, and only receives datagrams from it. The source
 * address is chosen like the output engine chooses it for the peer, and kept.
 * A socket that is not bound gets an ephemeral port. A connected socket may
 * be connected again to another peer, and keeps its local address.
 *
 * @param remote Address of the peer. A specified IPv4 address.
 * @param port   Port of the peer. Must be nonzero.
 * @param now    Time of the call, in monotonic nanoseconds.
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument, a malformed or
 *         unspecified address or a zero port, OS_EAFNOSUPPORT for an address
 *         that is not IPv4, OS_ENOENT for a stale reference,
 *         OS_ENOTCONNECTED after the module was quiesced, the error of
 *         NetOutputQueryChoice if no source can be chosen (for example
 *         OS_ENETUNREACH without a route, or OS_EPERMISSIONS for a broadcast
 *         address without NetUdpSocketSetBroadcast), or the error of the port
 *         table: OS_EADDRINUSE if the address and port are in use, OS_EBUSY
 *         if it is full. The socket is unchanged on failure.
 */
__EXTERN oserr_t
NetUdpSocketConnect(
    _In_ NetUdp_t*                udp,
    _In_ const NetUdpSocketRef_t* ref,
    _In_ const NetAddress_t*      remote,
    _In_ uint16_t                 port,
    _In_ uint64_t                 now);

/**
 * @brief Sends one datagram. A socket that is not bound is bound to the
 * wildcard and an ephemeral port first, and stays bound when the send fails
 * later. NetUdpSendCompleted_t reports the end of an accepted datagram.
 *
 * @param destination Address to send to, or NULL for a connected socket, which
 *                    sends to its peer. A specified IPv4 address.
 * @param port        Port to send to, or 0 for a connected socket.
 * @param payload     Sealed packet with the bytes after the UDP header. On
 *                    success the module takes it over and clears the
 *                    reference. On failure it stays with the caller.
 * @param cookie      Handed back to the SendCompleted function.
 * @param now         Time of the call, in monotonic nanoseconds.
 * @return OS_EOK if the datagram was accepted, OS_EINVALPARAMS for a missing
 *         argument, a malformed or unspecified destination or a zero port,
 *         OS_EAFNOSUPPORT for a destination that is not IPv4, OS_ENOENT for a
 *         stale reference or a payload that was released already,
 *         OS_ENOTCONNECTED after the module was quiesced or for an
 *         unconnected socket without a destination,
 *         OS_EISCONNECTED for a connected socket with a destination, OS_EBUSY
 *         if MaxSends datagrams wait already, the error of the implicit bind,
 *         or the error of NetOutputSubmit, for example OS_EMSGSIZE for a
 *         datagram larger than the MTU, or OS_EPERMISSIONS for a broadcast
 *         address without NetUdpSocketSetBroadcast.
 */
__EXTERN oserr_t
NetUdpSocketSend(
    _In_    NetUdp_t*                udp,
    _In_    const NetUdpSocketRef_t* ref,
    _In_    const NetAddress_t*      destination,
    _In_    uint16_t                 port,
    _InOut_ NetPacketRef_t*          payload,
    _In_    uint64_t                 cookie,
    _In_    uint64_t                 now);

/**
 * @brief Sends one datagram from payload spans in caller memory, ordered from
 * spans[0] through spans[spanCount - 1]. Follows the rules of NetUdpSocketSend.
 * Spans are read only during this call: bytes go directly into the transmit
 * frame when the output engine sends immediately, or into a copied packet when
 * the datagram must wait. Caller memory may be reused as soon as this returns.
 * A datagram copied directly into a frame cannot be rebuilt if the adapter
 * fails to send it. Its completion callback reports that failure status
 * directly.
 *
 * @param spans     Payload spans, or NULL when spanCount is zero.
 * @param spanCount At most NET_UDP_MAX_SPANS. Zero sends an empty datagram.
 * @return The same statuses as NetUdpSocketSend, except packet-reference
 *         errors. OS_EINVALPARAMS also covers too many spans or a nonzero
 *         span with NULL Data. OS_EMSGSIZE also covers payloads exceeding
 *         NET_UDP_MAX_PAYLOAD bytes. OS_EBUSY also covers a packet context
 *         without room to copy a queued datagram.
 */
__EXTERN oserr_t
NetUdpSocketSendBytes(
    _In_ NetUdp_t*                udp,
    _In_ const NetUdpSocketRef_t* ref,
    _In_ const NetAddress_t*      destination,
    _In_ uint16_t                 port,
    _In_ const NetUdpSpan_t*      spans,
    _In_ uint32_t                 spanCount,
    _In_ uint64_t                 cookie,
    _In_ uint64_t                 now);

/**
 * @brief Sends one datagram like NetUdpSocketSendBytes, pinned to a specific
 * interface. The output engine considers only routes on that interface. A
 * broadcast destination needs NetUdpSocketSetBroadcast like any other send. A
 * datagram to 255.255.255.255 uses the 255.255.255.255/32 route that the
 * stack adds with every Ethernet interface, and sends from an interface
 * address, or from 0.0.0.0 if the interface has none and the socket is bound
 * to 0.0.0.0.
 *
 * @param interface Interface through which the datagram must be sent.
 * @return The same statuses as NetUdpSocketSendBytes. OS_EINVALPARAMS also
 *         covers a missing or invalid interface, and
 *         output-engine errors also cover a removed interface (OS_ENOENT) or
 *         missing route.
 */
__EXTERN oserr_t
NetUdpSocketSendBytesOn(
    _In_ NetUdp_t*                udp,
    _In_ const NetUdpSocketRef_t* ref,
    _In_ const NetInterfaceRef_t* interface,
    _In_ const NetAddress_t*      destination,
    _In_ uint16_t                 port,
    _In_ const NetUdpSpan_t*      spans,
    _In_ uint32_t                 spanCount,
    _In_ uint64_t                 cookie,
    _In_ uint64_t                 now);

/**
 * @brief Enables or disables sending to broadcast addresses on a socket
 * (SO_BROADCAST). Broadcast is disabled by default on new sockets. The output
 * engine checks this setting when selecting a route for each datagram or
 * connect request.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument or an unknown value,
 *         or OS_ENOENT for a stale reference.
 */
__EXTERN oserr_t
NetUdpSocketSetBroadcast(
    _In_ NetUdp_t*                udp,
    _In_ const NetUdpSocketRef_t* ref,
    _In_ enum NetUdpBroadcast     broadcast);

/**
 * @brief Closes a socket. Its reference becomes stale and its port is freed
 * immediately. Datagrams already queued in the output engine still complete,
 * without invoking SendCompleted. The socket record is freed once the final
 * completion arrives.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument, or OS_ENOENT for a
 *         stale reference.
 */
__EXTERN oserr_t
NetUdpSocketClose(
    _In_ NetUdp_t*                udp,
    _In_ const NetUdpSocketRef_t* ref);

/**
 * @brief Copies the local and remote addresses and ports of a socket.
 * LocalAddress has family NET_FAMILY_NONE while unbound, and RemoteAddress has
 * family NET_FAMILY_NONE while unconnected.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument, or OS_ENOENT for a
 *         stale reference.
 */
__EXTERN oserr_t
NetUdpSocketGetTuple(
    _In_  NetUdp_t*                udp,
    _In_  const NetUdpSocketRef_t* ref,
    _Out_ NetPortTuple_t*          tupleOut);

/**
 * @brief Copies out the counters of the module.
 */
__EXTERN void
NetUdpGetStats(
    _In_  NetUdp_t*      udp,
    _Out_ NetUdpStats_t* statsOut);

#endif //!__NETD_UDP_UDP_H__
