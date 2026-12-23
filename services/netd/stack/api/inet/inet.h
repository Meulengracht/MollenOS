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
 * (ds/streambuffer.h). The pipes of a datagram socket carry one datagram per
 * packet: a struct packethdr, an address and the payload, as
 * librt/libos/services/net.c writes and reads them. The pipes of a stream
 * socket carry plain bytes. The stack worker reads the send pipe and writes
 * the receive pipe itself, so the bytes never pass through the socket manager.
 *
 * This is the only header of the stack that sockets/ includes. It names
 * nothing of the stack: no packet and no transport. The stack side of a socket
 * is named by a reference with a slot and a generation, so a reference to a
 * closed socket is refused.
 *
 * Lifetime. NetInetSocketOpen takes the two pipes. The stack reads and writes
 * them until the Released hook runs for the key of the socket, and the caller
 * must keep them mapped until then. Released follows NetInetSocketClose, and it
 * can run before that call has returned. The shutdown of the stack closes every
 * socket that is still open, and Released follows for each of them as well.
 *
 * For a stream socket Released can come much later than the close. The bytes
 * left in the send pipe are still sent, and the pipes are needed until the peer
 * acknowledged all of them or the connection failed.
 *
 * The end of a stream. The stack ends a pipe with streambuffer_end. A reader
 * of an ended receive pipe takes the bytes that are left and then gets 0, and
 * a writer of an ended send pipe gets 0 at once. When an error ended the
 * connection, NetInetSocketTakeError returns it. The error is stored before
 * the pipes are ended, so a client that sees the end also finds the error.
 *
 * Incoming connections. Only the caller can make pipes, so a connection that
 * reaches a listener waits for them before it is answered. Notify reports
 * NET_INET_EVENT_INCOMING for the listener. The caller takes the connection
 * with NetInetSocketNextIncoming, makes a socket with pipes for it and hands
 * them over with NetInetSocketOpenIncoming. The stack then answers the peer.
 * Notify reports NET_INET_EVENT_ACCEPTABLE for the new socket when the
 * handshake ended. A connection that the caller has no use for goes back with
 * NetInetSocketRefuseIncoming.
 *
 * Every function here may be called from any thread. No function may be called
 * for a socket during or after NetInetSocketClose of the same socket, because
 * its record can get a new socket at any time from then on. The socket manager
 * keeps to this with its execution lock.
 *
 * The callers must stop before the stack is destroyed: every call of a function
 * here has returned by then, and no other one follows. A call can still use the
 * memory of the layer after the stack worker has released its socket, and the
 * stack does not wait for it. Only host tests destroy a stack.
 *
 * The hooks run on the stack worker and must not block.
 * docs/inet-sockets-design.md describes the data paths of datagram sockets,
 * docs/tcp-design.md those of stream sockets, and docs/threading.md places them
 * among the threads of netd.
 */

#ifndef __NETD_INET_INET_H__
#define __NETD_INET_INET_H__

#include <ds/streambuffer.h>
#include <os/osdefs.h>
#include <os/types/net.h>

// The most sockets of one layer. Each socket has one bit in the 64-bit masks
// of the layer (see inet-private.h). A listener, an incoming connection and a
// closed stream socket that still sends its last bytes count as sockets too.
#define NET_INET_MAX_SOCKETS 64

typedef struct NetInet NetInet_t;

/**
 * @brief Transport kind of an Internet socket.
 */
enum NetInetSocketKind {
    NET_INET_SOCKET_NONE = 0,
    // UDP.
    NET_INET_SOCKET_DATAGRAM,
    // TCP. The socket becomes a connection with NetInetSocketConnect or a
    // listener with NetInetSocketListen.
    NET_INET_SOCKET_STREAM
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
    // New datagrams or new bytes of a stream are in the receive pipe. The
    // socket manager posts IOSETIN on the socket handle, for clients that wait
    // in an I/O set.
    NET_INET_EVENT_RECEIVED = 0,
    // A bind, connect or listen ended. NetInetSocketTakeResult returns its
    // result.
    NET_INET_EVENT_RESULT,
    // A connection reached the listener that the event names. The caller takes
    // it with NetInetSocketNextIncoming. The kernel can merge the posts of
    // several events, so the caller goes on until OS_ENOENT.
    NET_INET_EVENT_INCOMING,
    // The handshake of a socket from NetInetSocketOpenIncoming ended. The
    // event names that socket and not its listener. NetInetSocketTakeResult
    // returns request ID 0 and OS_EOK for a connection that can be accepted,
    // or the error of a handshake that failed. The caller closes the socket
    // after an error.
    NET_INET_EVENT_ACCEPTABLE,
    // No more bytes come into the receive pipe of a stream socket: the peer
    // closed its side, the connection ended with an error, or the client shut
    // down its receive side. The pipe is ended already. The event can come more
    // than once, for each of these reasons. The socket manager posts IOSETIN,
    // so a client in an I/O set reads the end of the stream.
    NET_INET_EVENT_ENDED
};

/**
 * @brief Callbacks invoked by the layer on the socket manager. Both run on the
 * stack worker, must not block, and receive Context.
 *
 * Notify reports an event for the socket opened with key. A burst of received
 * datagrams or segments produces one notification per pass.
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
 * @brief Which directions of a connection NetInetSocketShutdown closes. The
 * values are bits, and BOTH is the two others together.
 */
enum NetInetShutdown {
    // The client reads no more (SHUT_RD).
    NET_INET_SHUTDOWN_RECEIVE = 0x1,
    // The client writes no more (SHUT_WR).
    NET_INET_SHUTDOWN_SEND    = 0x2,
    NET_INET_SHUTDOWN_BOTH    = 0x3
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
 * the send pipe after NetInetSocketSendReady. It writes received datagrams
 * into the receive pipe once a datagram socket is bound, and received bytes
 * once a stream socket is connected.
 *
 * @param kind    Transport kind of the socket: NET_INET_SOCKET_DATAGRAM or
 *                NET_INET_SOCKET_STREAM.
 * @param key     Value passed back to hooks, such as the socket handle ID.
 * @param send    Send pipe. Must stay mapped until Released runs.
 * @param receive Receive pipe. Must stay mapped until Released runs.
 * @param refOut  Receives the socket reference.
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument, an unsupported
 *         socket kind, or a pipe whose header capacity does not match
 *         Capacity, OS_EBUSY if all socket records are in use, or
 *         OS_ENOTCONNECTED while the stack shuts down. A shutdown that starts
 *         during the call can also let it succeed. It then closes the socket
 *         like every other one, and Released follows.
 */
__EXTERN oserr_t
NetInetSocketOpen(
    _In_  NetInet_t*             inet,
    _In_  enum NetInetSocketKind kind,
    _In_  uint64_t               key,
    _In_  const NetInetPipe_t*   send,
    _In_  const NetInetPipe_t*   receive,
    _Out_ NetInetSocketRef_t*    refOut);

/**
 * @brief Closes a socket. A bind, connect or listen that has not ended is
 * cancelled, and its result is dropped. Released follows on the stack worker.
 *
 * The caller must have made sure that no client uses the pipes any more. A
 * stream socket with unread bytes in its receive pipe resets its connection.
 * Otherwise the bytes in the send pipe are sent, the end of the stream follows
 * them, and Released comes when the peer acknowledged both or the connection
 * failed. Closing a listener drops the connections that
 * NetInetSocketNextIncoming has not handed out. Those that were handed out
 * and opened are sockets of their own, and the caller closes each of them.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument, or OS_ENOENT for a
 *         stale reference or a socket that is closed already, also by the
 *         shutdown of the stack.
 */
__EXTERN oserr_t
NetInetSocketClose(
    _In_ NetInet_t*                inet,
    _In_ const NetInetSocketRef_t* ref);

/**
 * @brief Asks the stack to bind a socket to a local address and port. The
 * result comes later: Notify reports NET_INET_EVENT_RESULT, and
 * NetInetSocketTakeResult returns the status that NetUdpSocketBind or
 * NetTcpSocketBind gave. Only one bind, connect or listen of a socket can wait
 * at a time.
 *
 * @param requestId Returned with the result, so the caller can find its
 *                  deferred reply.
 * @param address   An AF_INET address in the layout of struct sockaddr_in.
 *                  0.0.0.0 is the wildcard, and port 0 asks for an
 *                  ephemeral port.
 * @return OS_EOK if the request was accepted, OS_EINVALPARAMS for a missing
 *         argument or an address shorter than an IPv4 address,
 *         OS_EAFNOSUPPORT for another family, OS_ENOENT for a stale
 *         reference or a closed socket, or OS_EBUSY while a bind, connect or
 *         listen of the socket waits or a result was not taken.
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
 * NetInetSocketBind. The status for a datagram socket is that of
 * NetUdpSocketConnect.
 *
 * The result of a stream socket comes when the handshake ended. Its status is
 * OS_EOK, OS_ECONNREFUSED when the peer refused the connection, OS_ETIMEOUT
 * when it did not answer, OS_EHOSTUNREACHABLE when its link address could not
 * be found, or an error of NetTcpSocketConnect, such as OS_ENETUNREACH without
 * a route. A failed handshake ends both pipes, and the socket can only be
 * closed after that.
 */
__EXTERN oserr_t
NetInetSocketConnect(
    _In_ NetInet_t*                inet,
    _In_ const NetInetSocketRef_t* ref,
    _In_ uint64_t                  requestId,
    _In_ const struct sockaddr*    address,
    _In_ socklen_t                 length);

/**
 * @brief Asks the stack to make a stream socket a listener, with the rules of
 * NetInetSocketBind. The status is that of NetTcpSocketListen. A socket that is
 * not bound gets the wildcard address and an ephemeral port. Calling it again
 * on a listener only changes the backlog.
 *
 * @param requestId Returned with the result.
 * @param backlog   The most connections of the listener that may be in their
 *                  handshake at once. 0 counts as 1, and TCP lowers a value
 *                  above its own limit. Connections that finished their
 *                  handshake and were not accepted yet are not counted. The
 *                  caller limits those.
 * @return The statuses of NetInetSocketBind that do not name an address, or
 *         OS_ENOTSUPPORTED for a datagram socket.
 */
__EXTERN oserr_t
NetInetSocketListen(
    _In_ NetInet_t*                inet,
    _In_ const NetInetSocketRef_t* ref,
    _In_ uint64_t                  requestId,
    _In_ uint32_t                  backlog);

/**
 * @brief Takes one connection of a listener that waits for its pipes. The peer
 * hears nothing until NetInetSocketOpenIncoming, and gives up or tries again
 * by itself if that takes too long. The connections come in no fixed order.
 * Each one takes a place among the sockets of the layer, so the caller must
 * open or refuse every connection it was given, also after it closed the
 * listener.
 *
 * @param listener    The listening socket.
 * @param incomingOut Receives the reference of the connection. It is only good
 *                    for NetInetSocketOpenIncoming and
 *                    NetInetSocketRefuseIncoming until the first of them
 *                    succeeded, and names the new socket after that.
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument, or OS_ENOENT for a
 *         stale reference or when no connection waits.
 */
__EXTERN oserr_t
NetInetSocketNextIncoming(
    _In_  NetInet_t*                inet,
    _In_  const NetInetSocketRef_t* listener,
    _Out_ NetInetSocketRef_t*       incomingOut);

/**
 * @brief Gives a connection from NetInetSocketNextIncoming its pipes. The
 * stack then answers the peer. The end of the handshake comes later as
 * NET_INET_EVENT_ACCEPTABLE, also when the peer gave up meanwhile. The socket
 * already has its local and peer address (NetInetSocketGetAddress). It is
 * closed with NetInetSocketClose like any other socket. While the stack shuts
 * down the call still succeeds. The connection is dropped without an event, and
 * Released follows.
 *
 * @param incoming The reference from NetInetSocketNextIncoming.
 * @param key      As for NetInetSocketOpen.
 * @param send     Empty send pipe. Must stay mapped until Released runs.
 * @param receive  Empty receive pipe. Must stay mapped until Released runs.
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument or a pipe whose
 *         header capacity does not match Capacity, or OS_ENOENT for a reference
 *         that names no such connection. After OS_EINVALPARAMS the connection
 *         still waits. The pipes are not used after any error, and Released does
 *         not follow.
 */
__EXTERN oserr_t
NetInetSocketOpenIncoming(
    _In_ NetInet_t*                inet,
    _In_ const NetInetSocketRef_t* incoming,
    _In_ uint64_t                  key,
    _In_ const NetInetPipe_t*      send,
    _In_ const NetInetPipe_t*      receive);

/**
 * @brief Drops a connection from NetInetSocketNextIncoming that gets no pipes.
 * Nothing is sent, so the peer tries again later. The reference is stale
 * afterwards.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument, or OS_ENOENT for a
 *         reference that names no such connection.
 */
__EXTERN oserr_t
NetInetSocketRefuseIncoming(
    _In_ NetInet_t*                inet,
    _In_ const NetInetSocketRef_t* incoming);

/**
 * @brief Takes the result of the bind, connect or listen that ended, or of the
 * handshake of an incoming connection. The next request can be made
 * afterwards.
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
 * datagrams or bytes. The worker is woken only when the socket was not already
 * marked ready, coalescing bursts into a single wake-up.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument, or OS_ENOENT for a
 *         stale reference.
 */
__EXTERN oserr_t
NetInetSocketSendReady(
    _In_ NetInet_t*                inet,
    _In_ const NetInetSocketRef_t* ref);

/**
 * @brief Tells the stack that the client read from the receive pipe of a stream
 * socket and freed enough room to tell the peer about (IOSETCREDIT). Without
 * this call a peer that stopped on a full pipe only learns of the room when it
 * asks again by itself. Several calls before the worker runs wake it once.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument, OS_ENOENT for a stale
 *         reference, or OS_ENOTSUPPORTED for a datagram socket.
 */
__EXTERN oserr_t
NetInetSocketReceiveCredit(
    _In_ NetInet_t*                inet,
    _In_ const NetInetSocketRef_t* ref);

/**
 * @brief Closes one or both directions of a connected stream socket. The call
 * returns before the stack worker acts on it. Closing a direction again does
 * nothing.
 *
 * SEND ends the send pipe for writers. The bytes that are in the pipe are still
 * sent, and the peer gets the end of the stream after the last of them.
 * RECEIVE ends the receive pipe for readers. The bytes in the pipe can still be
 * read. Bytes that arrive later are acknowledged and dropped. If the pipe is
 * full, the peer stays stopped until the client reads or closes.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument or an unknown
 *         direction, OS_ENOENT for a stale reference, OS_ENOTSUPPORTED for a
 *         datagram socket, or OS_ENOTCONNECTED for a socket without a
 *         connection. A listener and a socket whose connect has not ended have
 *         none.
 */
__EXTERN oserr_t
NetInetSocketShutdown(
    _In_ NetInet_t*                inet,
    _In_ const NetInetSocketRef_t* ref,
    _In_ enum NetInetShutdown      directions);

/**
 * @brief Copies the local or peer address of a socket in struct sockaddr_in
 * layout (sizeof(struct sockaddr) bytes). An unbound socket reports 0.0.0.0
 * and port 0 as its local address.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument, OS_ENOENT for a
 *         stale reference, or OS_ENOTCONNECTED when requesting the peer of an
 *         unconnected socket. A stream socket has no peer before its connect
 *         succeeded, and none after an error ended its connection. A socket
 *         from NetInetSocketOpenIncoming has one until its handshake fails.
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
 * are stored here because the client's send call already returned. For a stream
 * socket it is the error that ended the connection, such as OS_ECONNRESET or
 * OS_ETIMEOUT. An error that NetInetSocketTakeResult returns is not stored
 * here as well.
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
