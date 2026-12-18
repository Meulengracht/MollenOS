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
 * The layer is a protocol module (core/module.h). It configures its hooks and
 * bind and connect handlers on the socket operation engine
 * (operations/operation.h) supplied to NetInetAdd. The engine keeps each
 * socket alive while a bind or connect of it waits, and its Released hook is
 * where a socket ends.
 */

#ifndef __NETD_INET_INET_MODULE_H__
#define __NETD_INET_INET_MODULE_H__

#include "inet.h"
#include "../../core/module.h"
#include "../operations/operation.h"
#include "../../protocols/udp/udp.h"

/**
 * @brief Settings of the layer.
 */
typedef struct NetInetConfig {
    // Maximum number of concurrent sockets, including closing ones. Between 1
    // and NET_INET_MAX_SOCKETS.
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
    // UDP had no send capacity and the socket had no in-flight datagram whose
    // completion could trigger a retry.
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
 * and each ends in SendsCompleted or SendsFailed. SendsHeld counts the times a
 * datagram stayed in its pipe to wait for room. Sockets is the number of
 * socket records in use at the time of the call.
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
    uint32_t Sockets;
} NetInetStats_t;

/**
 * @brief Creates the layer, configures its hooks and bind/connect handlers on
 * engine, and adds the layer to the stack. Add engine to the stack beforehand
 * (via NetOpAdd) so the engine quiesces before this layer during shutdown.
 * Call it like NetCoreAddModule, before the worker starts.
 *
 * @param services What the stack offers (see NetCoreGetServices).
 * @param udp      The UDP module the sockets use.
 * @param engine   Operation engine created without hooks for this layer.
 * @param config   Settings. The layer keeps a copy.
 * @param inetOut  Receives the layer. The stack frees it.
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument or a setting out of
 *         its range, OS_EOOM, or the error of NetOpSetHooks, NetOpSetHandlers
 *         or AddModule. After an error the stack must be destroyed.
 */
__EXTERN oserr_t
NetInetAdd(
    _In_  const NetModuleServices_t* services,
    _In_  NetUdp_t*                  udp,
    _In_  NetOpEngine_t*             engine,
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
