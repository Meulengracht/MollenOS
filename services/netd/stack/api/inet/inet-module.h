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
 * Internet sockets of the stack: the side the stack sees. The runtime adds the
 * layer with NetInetAdd, and the host tests read its counters. The socket
 * manager uses inet.h and never this header, since it names the stack.
 *
 * The layer is a protocol module (core/module.h). A bind, a connect, a listen or
 * a close waits in the record of its socket until the worker serves the socket.
 * The shutdown of the stack closes every socket that is still open.
 */

#ifndef __NETD_INET_INET_MODULE_H__
#define __NETD_INET_INET_MODULE_H__

#include "inet.h"
#include "../../core/module.h"
#include "../../protocols/tcp/tcp.h"
#include "../../protocols/udp/udp.h"

/**
 * @brief Settings of the layer.
 */
typedef struct NetInetConfig {
    // Maximum number of concurrent sockets, including closing ones and incoming
    // connections. Between 1 and NET_INET_MAX_SOCKETS.
    uint32_t MaxSockets;
    // Maximum number of datagrams per socket in flight in UDP at once. Must be
    // nonzero.
    uint32_t SendsPerSocket;
    // Maximum number of datagrams drained from one send pipe per work item
    // before moving to the next ready socket. Must be nonzero.
    uint32_t SendBudget;
} NetInetConfig_t;

/**
 * @brief Reason a datagram from a send pipe was dropped. Each dropped datagram
 * is counted under one reason.
 */
enum NetInetSendDrop {
    // Malformed pipe packet: header lengths do not match packet size, or the
    // destination sockaddr is too short.
    NET_INET_SEND_DROP_MALFORMED = 0,
    // UDP or the output engine rejected the datagram permanently (for example
    // missing route, oversized payload, or non-IPv4 destination). The error is
    // saved for NetInetSocketTakeError.
    NET_INET_SEND_DROP_REFUSED,
    // There was no room to send, and UDP had no datagram under way whose end
    // could trigger a retry.
    NET_INET_SEND_DROP_NO_ROOM,
    // The socket had no underlying UDP socket and opening one failed.
    NET_INET_SEND_DROP_NO_SOCKET,
    NET_INET_SEND_DROP_COUNT
};

/**
 * @brief Why a received datagram was not written into a receive pipe.
 */
enum NetInetReceiveDrop {
    // The pipe had no room for it, which UDP allows.
    NET_INET_RECEIVE_DROP_FULL = 0,
    // The pipe is not used any more, because its shared header changed.
    NET_INET_RECEIVE_DROP_BROKEN_PIPE,
    // The stack failed to copy or read a datagram it holds. The datagram does
    // not reach the pipe.
    NET_INET_RECEIVE_DROP_INTERNAL,
    NET_INET_RECEIVE_DROP_COUNT
};

/**
 * @brief Counters of the layer. SendsAccepted counts the datagrams UDP took,
 * and each ends in SendsCompleted or SendsFailed, unless its socket is closed
 * first. SendsHeld counts the times a datagram stayed in its pipe to wait for
 * room. Notifications counts the RECEIVED events of both kinds of sockets.
 * Sockets is the number of socket records in use at the time of the call. The
 * Stream counters are for stream sockets only. The bytes and segments of a
 * connection are counted by TCP (NetTcpStats_t).
 */
typedef struct NetInetStats {
    uint64_t SendsAccepted;
    uint64_t SendsCompleted;
    uint64_t SendsFailed;
    uint64_t SendsHeld;
    uint64_t SendDropped[NET_INET_SEND_DROP_COUNT];
    uint64_t Received;
    uint64_t ReceiveDropped[NET_INET_RECEIVE_DROP_COUNT];
    uint64_t Notifications;
    uint64_t BrokenPipes;
    // Incoming connections that the layer took from TCP, and those it refused
    // at once because it had no room for them.
    uint64_t StreamIncoming;
    uint64_t StreamIncomingRefused;
    // Connections that an error ended while the socket was open. A handshake
    // that failed is not counted.
    uint64_t StreamAborted;
    // Sockets that were closed with unread bytes or broken pipes, which resets
    // the connection.
    uint64_t StreamClosedWithReset;
    // Bytes that arrived after the client shut down its receive side.
    uint64_t StreamBytesDiscarded;
    uint32_t Sockets;
} NetInetStats_t;

/**
 * @brief Creates the layer and adds it to the stack. Add tcp to the stack
 * beforehand, so it quiesces before this layer during shutdown. The layer gives
 * up its closing stream sockets when it quiesces, and TCP must not call their
 * functions any more by then. Call it like NetCoreAddModule, before the worker
 * starts.
 *
 * @param services What the stack offers (see NetCoreGetServices).
 * @param udp      The UDP module the datagram sockets use.
 * @param tcp      The TCP module the stream sockets use.
 * @param config   Settings. The layer keeps a copy.
 * @param inetOut  Receives the layer. The stack frees it.
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument or a setting out of
 *         its range, OS_EOOM, or the error of AddModule. After an error the
 *         stack must be destroyed.
 */
__EXTERN oserr_t
NetInetAdd(
    _In_  const NetModuleServices_t* services,
    _In_  NetUdp_t*                  udp,
    _In_  NetTcp_t*                  tcp,
    _In_  const NetInetConfig_t*     config,
    _Out_ NetInet_t**                inetOut);

/**
 * @brief Copies out the counters. Stack worker only, or after the worker has
 * stopped.
 */
__EXTERN void
NetInetGetStats(
    _In_  NetInet_t*      inet,
    _Out_ NetInetStats_t* statsOut);

#endif //!__NETD_INET_INET_MODULE_H__
