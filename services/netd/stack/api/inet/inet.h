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
 * Internet sockets of the stack: the interface for the socket manager.
 *
 * An Internet socket of the socket manager (sockets/) has two shared pipes
 * with its client, a send pipe and a receive pipe. Each is a streambuffer
 * that carries one datagram per packet: a struct packethdr, an address and
 * the payload, as librt/libos/services/net.c writes and reads them. The stack
 * worker reads the send pipe and writes the receive pipe itself, so the bytes
 * of a datagram never pass through the socket manager.
 *
 * This is the only header of the stack that sockets/ includes. It names
 * nothing of the stack: no packet, no UDP socket and no operation engine. The
 * stack side of a socket is named by a reference with a slot and a
 * generation, so a reference to a closed socket is refused.
 *
 * Lifetime. NetInetSocketOpen takes the two pipes. The stack reads and writes
 * them until the Released hook runs for the key of the socket, and the caller
 * must keep them mapped until then. Released follows NetInetSocketClose once
 * every bind or connect of the socket has ended, and it is the only place
 * where the socket record is given back.
 *
 * Every function here may be called from any thread. The hooks run on the
 * stack worker and must not block. docs/inet-sockets-design.md describes the
 * data paths, and docs/threading.md places them among the threads of netd.
 */

#ifndef __NETD_INET_INET_H__
#define __NETD_INET_INET_H__

#include <ds/streambuffer.h>
#include <os/osdefs.h>
#include <os/types/net.h>

// The most sockets of one layer. Each socket has one bit in the 64-bit masks
// of the layer (see inet-private.h).
#define NET_INET_MAX_SOCKETS 64

typedef struct NetInet NetInet_t;

/**
 * @brief Transport kind of an Internet socket. Only UDP datagram sockets are
 * implemented.
 */
enum NetInetSocketKind {
    NET_INET_SOCKET_NONE = 0,
    NET_INET_SOCKET_DATAGRAM
};

/**
 * @brief Identifies one socket. The generation changes every time the slot
 * gets a new socket. A zero generation is invalid.
 */
typedef struct NetInetSocketRef {
    uint32_t Slot;
    uint64_t Generation;
} NetInetSocketRef_t;

/**
 * @brief One shared pipe of a socket. Capacity is the capacity that netd gave
 * the ring when it made it. The stack compares it with the capacity in the
 * shared header before it uses the pipe, and stops using a pipe whose header
 * no longer matches.
 */
typedef struct NetInetPipe {
    streambuffer_t* Stream;
    size_t          Capacity;
} NetInetPipe_t;

/**
 * @brief What the Notify hook reports for a socket.
 */
enum NetInetEvent {
    // New datagrams are in the receive pipe. The socket manager posts IOSETIN
    // on the socket handle, for clients that wait in an I/O set.
    NET_INET_EVENT_RECEIVED = 0,
    // A bind or connect ended. NetInetSocketTakeResult returns its result.
    NET_INET_EVENT_RESULT
};

/**
 * @brief Callbacks invoked by the layer on the socket manager. Both run on the
 * stack worker, must not block, and receive Context.
 *
 * Notify reports an event for the socket opened with key. A burst of received
 * datagrams produces one notification per pass.
 *
 * Released signals that the stack has finished using the socket opened with
 * key and its pipes. It runs exactly once per opened socket.
 */
typedef struct NetInetHooks {
    void* Context;
    void  (*Notify)(void* context, uint64_t key, enum NetInetEvent event);
    void  (*Released)(void* context, uint64_t key);
} NetInetHooks_t;

/**
 * @brief Which address of a socket NetInetSocketGetAddress copies.
 */
enum NetInetAddressKind {
    NET_INET_ADDRESS_LOCAL = 0,
    NET_INET_ADDRESS_PEER
};

/**
 * @brief Whether a socket may send to a broadcast address (SO_BROADCAST).
 */
enum NetInetBroadcast {
    NET_INET_BROADCAST_DENIED = 0,
    NET_INET_BROADCAST_ALLOWED
};

/**
 * @brief Sets the hooks. Call it once, before the first socket is opened. The
 * hooks are read by the stack worker without a lock, so they cannot change
 * while sockets exist.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument or a missing
 *         Released hook, or OS_EBUSY while a socket exists.
 */
__EXTERN oserr_t
NetInetSetHooks(
    _In_ NetInet_t*            inet,
    _In_ const NetInetHooks_t* hooks);

/**
 * @brief Opens a socket. It starts unbound and unconnected. The stack reads
 * the send pipe after NetInetSocketSendReady, and writes received datagrams
 * into the receive pipe once the socket is bound.
 *
 * @param kind    Transport kind of the socket. Must be NET_INET_SOCKET_DATAGRAM.
 * @param client  Process group ID associated with the socket.
 * @param key     Value passed back to hooks, such as the socket handle ID.
 * @param send    Send pipe. Must stay mapped until Released runs.
 * @param receive Receive pipe. Must stay mapped until Released runs.
 * @param refOut  Receives the socket reference.
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument, an unsupported
 *         socket kind, or a pipe whose header capacity does not match
 *         Capacity, OS_EBUSY if all socket or client records are in use, or
 *         OS_ENOTCONNECTED while the stack shuts down.
 */
__EXTERN oserr_t
NetInetSocketOpen(
    _In_  NetInet_t*             inet,
    _In_  enum NetInetSocketKind kind,
    _In_  uint64_t               client,
    _In_  uint64_t               key,
    _In_  const NetInetPipe_t*   send,
    _In_  const NetInetPipe_t*   receive,
    _Out_ NetInetSocketRef_t*    refOut);

/**
 * @brief Closes a socket. A bind or connect that has not run yet is cancelled,
 * and its result is dropped. Released follows on the stack worker.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument, or OS_ENOENT for a
 *         stale reference or a socket that is closed already.
 */
__EXTERN oserr_t
NetInetSocketClose(
    _In_ NetInet_t*                inet,
    _In_ const NetInetSocketRef_t* ref);

/**
 * @brief Asks the stack to bind a socket to a local address and port. The
 * result comes later: Notify reports NET_INET_EVENT_RESULT, and
 * NetInetSocketTakeResult returns the status that NetUdpSocketBind gave.
 * Only one bind or connect of a socket can wait at a time.
 *
 * @param requestId Returned with the result, so the caller can find its
 *                  deferred reply.
 * @param address   An AF_INET address in the layout of struct sockaddr_in.
 *                  0.0.0.0 is the wildcard, and port 0 asks for an
 *                  ephemeral port.
 * @return OS_EOK if the request was accepted, OS_EINVALPARAMS for a missing
 *         argument or an address shorter than an IPv4 address,
 *         OS_EAFNOSUPPORT for another family, OS_ENOENT for a stale
 *         reference, OS_EBUSY while a bind or connect of the socket waits or
 *         its result was not taken, or OS_ENOTCONNECTED for a socket that is
 *         closing.
 */
__EXTERN oserr_t
NetInetSocketBind(
    _In_ NetInet_t*                inet,
    _In_ const NetInetSocketRef_t* ref,
    _In_ uint64_t                  requestId,
    _In_ const struct sockaddr*    address,
    _In_ socklen_t                 length);

/**
 * @brief Asks the stack to connect a socket to a peer, with the rules of
 * NetInetSocketBind. The status is that of NetUdpSocketConnect.
 */
__EXTERN oserr_t
NetInetSocketConnect(
    _In_ NetInet_t*                inet,
    _In_ const NetInetSocketRef_t* ref,
    _In_ uint64_t                  requestId,
    _In_ const struct sockaddr*    address,
    _In_ socklen_t                 length);

/**
 * @brief Takes the result of the bind or connect that ended. The next bind or
 * connect can be asked for afterwards.
 *
 * @return OS_EOK with the request ID and its status, OS_EINVALPARAMS for a
 *         missing argument, or OS_ENOENT for a stale reference or when no
 *         result is waiting.
 */
__EXTERN oserr_t
NetInetSocketTakeResult(
    _In_  NetInet_t*                inet,
    _In_  const NetInetSocketRef_t* ref,
    _Out_ uint64_t*                 requestIdOut,
    _Out_ oserr_t*                  statusOut);

/**
 * @brief Notifies the stack that a socket's send pipe contains outgoing
 * datagrams. The worker is woken only when the socket was not already marked
 * ready, coalescing bursts into a single wake-up.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument, or OS_ENOENT for a
 *         stale reference.
 */
__EXTERN oserr_t
NetInetSocketSendReady(
    _In_ NetInet_t*                inet,
    _In_ const NetInetSocketRef_t* ref);

/**
 * @brief Copies the local or peer address of a socket in struct sockaddr_in
 * layout (sizeof(struct sockaddr) bytes). An unbound socket reports 0.0.0.0
 * and port 0 as its local address.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument, OS_ENOENT for a
 *         stale reference, or OS_ENOTCONNECTED when requesting the peer of an
 *         unconnected socket.
 */
__EXTERN oserr_t
NetInetSocketGetAddress(
    _In_  NetInet_t*                inet,
    _In_  const NetInetSocketRef_t* ref,
    _In_  enum NetInetAddressKind   kind,
    _Out_ struct sockaddr*          addressOut);

/**
 * @brief Reads and clears the last asynchronous error recorded on a socket
 * (SO_ERROR). Errors from send-pipe datagrams that fail on the stack worker
 * are stored here because the client's send call already returned.
 *
 * @return OS_EOK with the stored error in errorOut (OS_EOK when no error was
 *         pending), OS_EINVALPARAMS for a missing argument, or OS_ENOENT for
 *         a stale reference.
 */
__EXTERN oserr_t
NetInetSocketTakeError(
    _In_  NetInet_t*                inet,
    _In_  const NetInetSocketRef_t* ref,
    _Out_ oserr_t*                  errorOut);

/**
 * @brief Enables or disables sending to broadcast addresses on a socket
 * (SO_BROADCAST). Broadcast is disabled by default on new sockets. The setting
 * applies to datagrams, binds, and connects processed by the stack worker
 * after this call completes. When disabled, a rejected broadcast datagram
 * records OS_EPERMISSIONS for NetInetSocketTakeError, and a connect to a
 * broadcast address fails with OS_EPERMISSIONS.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument or an unknown value,
 *         or OS_ENOENT for a stale reference.
 */
__EXTERN oserr_t
NetInetSocketSetBroadcast(
    _In_ NetInet_t*                inet,
    _In_ const NetInetSocketRef_t* ref,
    _In_ enum NetInetBroadcast     broadcast);

/**
 * @brief Reads the broadcast setting stored by NetInetSocketSetBroadcast.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument, or OS_ENOENT for a
 *         stale reference.
 */
__EXTERN oserr_t
NetInetSocketGetBroadcast(
    _In_  NetInet_t*                inet,
    _In_  const NetInetSocketRef_t* ref,
    _Out_ enum NetInetBroadcast*    broadcastOut);

#endif //!__NETD_INET_INET_H__
