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
 * Private records and functions of the Internet socket layer, shared by its
 * source files:
 *
 *   inet.c     the layer as a module, socket record lifecycle (open, close,
 *              release), pipe validation, the work source and the shutdown
 *   control.c  the request slot of a socket (bind, connect and listen), lazy
 *              UDP open, published addresses and socket options
 *   send.c     reading datagrams from send pipes and sending them with UDP
 *   receive.c  writing received datagrams into receive pipes, and the
 *              notifications for them
 *   stream.c   stream sockets: the functions that connect TCP to the two pipes
 *              of a socket, connect, listen, incoming connections, shutdown
 *              and the end of a connection. The calls that only mark a socket
 *              for the worker are in inet.c, and so are those that hand an
 *              incoming connection to the caller and back.
 *
 * Code outside the layer uses inet.h or inet-module.h and never this file.
 *
 * Threads. A socket record is taken by the thread that opens the socket, with
 * a compare and exchange of State from FREE to OPENING. That thread fills in
 * the setup fields and stores OPEN with release ordering. From then on the
 * setup fields only change again after the stack worker stored FREE. The fields
 * marked "worker only" get their starting values in OPENING. After that the
 * stack worker alone touches them, and only while State is OPEN or CLOSING. The
 * request slot changes hands with its own State. The others are atomics, and
 * each says who writes it. An incoming connection starts on the worker and has
 * more states. The slot and these states are described below.
 *
 * Masks. Every socket has bit (1 << slot) in six 64-bit masks of the layer.
 * ReadyMask says that the worker should look at a socket: its send pipe has
 * datagrams or bytes, or a request, a shutdown, a close or an incoming
 * connection waits in its record. CreditMask says that a client made room in the
 * receive pipe of a stream socket. Any thread sets a bit in these two, and the
 * worker takes the whole mask with one exchange. TakenMask and TakenCreditMask hold the sockets
 * the worker took from them and has not served yet. WaitMask holds the sockets
 * that wait for room in UDP. NotifyMask holds the sockets whose receive pipe got
 * datagrams or bytes in this pass, until the end of the pass. The last four
 * belong to the worker.
 *
 * Requests. A bind, a connect or a listen is one request, and a record has one
 * slot for it (NetInetRequest_t). The State of the slot says whose turn it is:
 *
 *   IDLE       nobody's. A caller takes the slot to PREPARING with a compare and
 *              exchange, so only one of two callers gets it.
 *   PREPARING  the caller that took it. It writes the request, stores QUEUED
 *              and then marks the socket in ReadyMask. A mark for something
 *              else can make the worker look at the slot before that. It leaves
 *              the slot alone then.
 *   QUEUED     the worker's. It runs the request when it serves the socket.
 *   PENDING    the worker's. A connect waits for the end of its handshake. The
 *              socket of an incoming connection starts here.
 *   READY      the caller's. NetInetSocketTakeResult reads the result and stores
 *              IDLE.
 *
 * A caller writes QUEUED and IDLE with release ordering and the worker READY.
 * The other side loads the state with acquire ordering before it reads the
 * slot. A request of a socket that was closed ends with its record.
 *
 * Closing. NetInetSocketClose moves the record from OPEN to CLOSING with a
 * compare and exchange, so only one of two closes gets the socket. It then marks
 * the socket in ReadyMask. No reference resolves to the record from CLOSING on.
 * The worker still serves a socket as an open one if it read OPEN before. The
 * mark serves the socket again, and the worker then closes its UDP or TCP
 * socket. A request that is QUEUED never runs, and a result is dropped. The
 * record of a datagram socket is freed at once. If TCP still has bytes or the
 * end of the stream to send, the record waits in CLOSING until TCP reports
 * NET_TCP_EVENT_RELEASED. The pipes and the record are given back after that,
 * and only then does Released of the socket manager run.
 *
 * Shutdown of the stack. The worker stores QUIESCING in State of the layer and
 * then moves every record from OPEN to CLOSING. Another thread can open a socket
 * at the same moment, so NetInetSocketOpen looks at the state of the layer
 * twice:
 *
 *   After it took the record. If it sees QUIESCING, it gives the record back and
 *   fails. If not, the worker finds a record that is not FREE and waits for it.
 *
 *   After it stored OPEN. If it sees QUIESCING, it marks the socket, and the
 *   worker closes every OPEN socket that it serves in that state. If not, OPEN
 *   was stored before QUIESCING, and the worker finds it.
 *
 * Each side stores its own state first and then loads the other one. These
 * stores and loads are sequentially consistent, so at least one side sees the
 * other. With weaker ordering both could miss it, and the record would be left
 * behind.
 *
 * Incoming connections. A connection crosses from the worker to the caller in a
 * socket record. No list and no lock is needed. State says whose turn it is,
 * and only the side whose turn it is touches the record:
 *
 *   INCOMING  set by the worker once the record is filled in. The caller takes
 *             the record to OFFERED. The worker takes it back when the listener
 *             closes. Both use a compare and exchange, so one of them gets it.
 *   OFFERED   the caller opens or refuses the connection. A compare and
 *             exchange to OPENING or REFUSED lets only one call have it.
 *   OPENING   as for every socket. The caller adds the pipes and stores OPEN.
 *             The request slot starts in PENDING.
 *   OPEN      as for every socket. The worker sees NET_INET_STREAM_INCOMING and
 *             gives the pipes to TCP.
 *   REFUSED   the worker drops the connection in TCP and frees the record.
 *
 * TCP can lose the connection at any time meanwhile, because the peer gave up
 * or the listener closed. The reference of it is then stale, and the worker
 * finds that out when it opens or refuses it.
 */

#ifndef __NETD_INET_INET_PRIVATE_H__
#define __NETD_INET_INET_PRIVATE_H__

#include "inet-module.h"
#include <stdatomic.h>

/**
 * The layout of struct sockaddr_in of the C library
 * (librt/libc/include/inet/internet.h), which the clients write into their
 * send pipes and read from their receive pipes. sin_len and sin_family are the
 * first two bytes, as in struct sockaddr. sin_port follows in network byte
 * order at offset 0 of sa_data, and the four bytes of sin_addr at offset 2.
 * The C library is not available to the host tests, so the offsets are named
 * here.
 */
#define NET_INET_SOCKADDR_PORT    0
#define NET_INET_SOCKADDR_ADDRESS 2
// The bytes up to and including sin_addr. A shorter address names no host.
#define NET_INET_SOCKADDR_MIN     (2 + NET_INET_SOCKADDR_ADDRESS + 4)
// The size of a whole struct sockaddr_in, which is the size of struct sockaddr.
#define NET_INET_SOCKADDR_SIZE    sizeof(struct sockaddr)

// The bits of NetInetRecord_t.Listener that hold the slot of the listener. Its
// generation is in the bits above them.
#define NET_INET_LISTENER_SLOT_BITS 6

_Static_assert(NET_INET_MAX_SOCKETS <= (1 << NET_INET_LISTENER_SLOT_BITS),
               "the slot of a listener does not fit NET_INET_LISTENER_SLOT_BITS");

/**
 * @brief State of the layer. It only changes once, when the shutdown of the
 * stack starts.
 */
enum NetInetState {
    // Sockets can be opened.
    NET_INET_ACCEPTING = 0,
    // The stack shuts down. No new socket is opened, and the worker closes every
    // socket.
    NET_INET_QUIESCING
};

/**
 * @brief Lifecycle state of one socket record. A socket goes FREE -> OPENING ->
 * OPEN -> CLOSING -> FREE. A record returns from OPENING to FREE if the stack
 * shuts down. An incoming connection goes FREE -> OPENING -> INCOMING ->
 * OFFERED -> OPENING -> OPEN, or from OFFERED to REFUSED -> FREE. The header
 * comment describes this path.
 */
enum NetInetRecordState {
    // No socket. NetInetSocketOpen can take the record.
    NET_INET_RECORD_FREE = 0,
    // One thread took the record and fills it in: the caller of
    // NetInetSocketOpen or NetInetSocketOpenIncoming, or the worker for a new
    // incoming connection. Nobody else touches it.
    NET_INET_RECORD_OPENING,
    // The socket exists. A close or the shutdown of the stack moves it to
    // CLOSING.
    NET_INET_RECORD_OPEN,
    // The socket was closed, and the record is the worker's. This tells every
    // thread that no reference resolves to the record. The worker closes the UDP
    // or TCP socket when it serves the record. TCP may still read the send pipe
    // of a stream socket, so the record and both pipes stay until it is done
    // with them. NET_INET_STREAM_DRAINING tells the worker how far the close is.
    NET_INET_RECORD_CLOSING,
    // An incoming connection that waits for NetInetSocketNextIncoming. The
    // worker filled in the record.
    NET_INET_RECORD_INCOMING,
    // NetInetSocketNextIncoming handed the connection out. It waits for
    // NetInetSocketOpenIncoming or NetInetSocketRefuseIncoming.
    NET_INET_RECORD_OFFERED,
    // The caller gave the connection back. The worker refuses it in TCP and
    // frees the record.
    NET_INET_RECORD_REFUSED
};

/**
 * @brief What a request asks for.
 */
enum NetInetRequestType {
    NET_INET_REQUEST_BIND = 0,
    NET_INET_REQUEST_CONNECT,
    // Stream sockets only.
    NET_INET_REQUEST_LISTEN
};

/**
 * @brief State of the request slot of a socket. It says whose turn it is. The
 * header comment describes the path of a request.
 */
enum NetInetRequestState {
    // No request waits, and no result is left to be taken.
    NET_INET_REQUEST_IDLE = 0,
    // A caller took the slot and writes its request.
    NET_INET_REQUEST_PREPARING,
    // The request is complete and waits for the worker.
    NET_INET_REQUEST_QUEUED,
    // The worker started a connect, and its handshake has not ended. The
    // handshake of an incoming connection waits here as well, without a
    // request.
    NET_INET_REQUEST_PENDING,
    // The request or the handshake ended. Id and Status hold the result until
    // NetInetSocketTakeResult takes it.
    NET_INET_REQUEST_READY
};

/**
 * @brief The request slot of a socket. It holds one bind, connect or listen
 * from the call until its result was taken.
 */
typedef struct NetInetRequest {
    // An enum NetInetRequestState. The header comment says who writes it.
    atomic_int              State;
    enum NetInetRequestType Type;
    // The request ID of the caller. Zero for the handshake of an incoming
    // connection.
    uint64_t                Id;
    // The address of a bind or a connect.
    NetAddress_t            Address;
    uint16_t                Port;
    // The backlog of a listen.
    uint32_t                Backlog;
    // The result. Valid in READY.
    oserr_t                 Status;
} NetInetRequest_t;

/**
 * @brief Tracks whether the socket has opened its underlying UDP socket. The
 * worker opens it lazily on the first bind, connect, or datagram because UDP
 * sockets belong to the worker thread while NetInetSocketOpen runs on another
 * thread.
 */
enum NetInetUdpState {
    NET_INET_UDP_NONE = 0,
    NET_INET_UDP_OPEN
};

/**
 * @brief Tracks whether a socket's shared pipes remain usable. If a pipe's
 * shared capacity no longer matches the capacity netd assigned, both pipes are
 * marked broken and ignored thereafter. The indices of a stream pipe that show
 * less than the stack knows to be there break the pipes as well, and the
 * connection is reset.
 */
enum NetInetPipeState {
    NET_INET_PIPES_USABLE = 0,
    NET_INET_PIPES_BROKEN
};

/**
 * @brief Whether a datagram that was taken from the send pipe waits for room
 * in UDP. Its packet is not ended while it waits, so it keeps its place in
 * the pipe.
 */
enum NetInetHeldState {
    NET_INET_HELD_NONE = 0,
    NET_INET_HELD_DATAGRAM
};

/**
 * @brief A datagram taken from a send pipe and checked. Packet is the read
 * context of the libds packet, at the first byte of the payload. Destination
 * has the family NET_FAMILY_NONE for a datagram without an address, which a
 * connected socket sends to its peer.
 */
typedef struct NetInetDatagram {
    streambuffer_packet_ctx_t Packet;
    NetAddress_t              Destination;
    uint16_t                  Port;
    uint32_t                  Length;
} NetInetDatagram_t;

/**
 * @brief UDP datagram state of one socket record. Worker only.
 */
typedef struct NetInetUdp {
    enum NetInetUdpState  State;
    NetUdpSocketRef_t     Socket;
    // The broadcast option that the UDP socket has.
    enum NetInetBroadcast Broadcast;
    enum NetInetHeldState HeldState;
    NetInetDatagram_t     Held;
    uint32_t              SendsInFlight;
} NetInetUdp_t;

/**
 * @brief Where a stream socket is between its open and its end. Worker only.
 * The states of RFC 9293 stay in TCP (enum NetTcpState). This one only says
 * what the layer has to do for the next call or event.
 */
enum NetInetStreamState {
    // No TCP socket exists yet. The first bind, connect or listen opens it.
    NET_INET_STREAM_NONE = 0,
    // The TCP socket exists, bound or not. It is no connection and no listener.
    NET_INET_STREAM_IDLE,
    // NetTcpSocketListen succeeded.
    NET_INET_STREAM_LISTENING,
    // A connect waits for the end of its handshake. Its request is PENDING.
    NET_INET_STREAM_CONNECTING,
    // An incoming connection that TCP handed out. TCP has not got the functions
    // of the socket yet, and the peer was not answered.
    NET_INET_STREAM_INCOMING,
    // An incoming connection whose handshake runs.
    NET_INET_STREAM_ACCEPTING,
    // The handshake succeeded. One or both directions may be shut down.
    NET_INET_STREAM_CONNECTED,
    // The handshake failed or an error ended the connection. Both pipes are
    // ended. A TCP socket that still exists is CLOSED and only waits to be
    // closed.
    NET_INET_STREAM_FAILED,
    // The TCP socket was closed and still sends. NET_TCP_EVENT_RELEASED ends
    // this. The record is in NET_INET_RECORD_CLOSING, which it enters before
    // the TCP socket is closed. This state adds that the close was done, so it
    // is not done again, and that TCP still uses the pipes.
    NET_INET_STREAM_DRAINING
};

/**
 * @brief What happens to bytes that arrive in order for a stream socket. The
 * module writes them into free room of the receive pipe in both cases.
 */
enum NetInetStreamReceive {
    // They become readable.
    NET_INET_STREAM_RECEIVE_DELIVER = 0,
    // The client shut down its receive side. They never become readable, and
    // the next bytes are written over them.
    NET_INET_STREAM_RECEIVE_DISCARD
};

/**
 * @brief TCP state of one socket record. Worker only.
 */
typedef struct NetInetStream {
    enum NetInetStreamState   State;
    // The TCP socket or, in INCOMING, the connection that TCP handed out. Not
    // valid in NONE and DRAINING. Its generation is zero in FAILED when TCP
    // dropped the connection before it became a socket.
    NetTcpSocketRef_t         Socket;
    enum NetInetStreamReceive Receive;
} NetInetStream_t;

/**
 * @brief One socket. See the header comment for who touches which field.
 */
typedef struct NetInetRecord {
    NetInet_t*             Inet;
    atomic_int             State;
    atomic_uint_least64_t  Generation;

    // Setup fields, written by the opener before it stores OPEN. For an
    // incoming connection the worker writes Kind before it stores INCOMING.
    enum NetInetSocketKind Kind;
    uint64_t               Key;
    NetInetPipe_t          Send;
    NetInetPipe_t          Receive;

    // The bind, connect or listen of the socket and its result.
    NetInetRequest_t       Request;

    // The last error of a datagram, or the error that ended a connection.
    // Written by the worker and taken by NetInetSocketTakeError. The worker
    // stores the error of a connection before it ends the pipes.
    atomic_int             LastError;

    // The addresses the worker publishes (see NetInetPublishAddresses), one
    // atomic per address. Each is packed as (address << 16) | port, and zero
    // means none. The worker stores them with release ordering, and readers
    // load them with acquire ordering. The peer of a stream socket is set while
    // it has a connection, and cleared when an error ends it. An incoming
    // connection has a peer from the start.
    atomic_uint_least64_t  PublishedLocal;
    atomic_uint_least64_t  PublishedPeer;

    // The broadcast option (an enum NetInetBroadcast), stored by
    // NetInetSocketSetBroadcast on any thread. The worker loads it relaxed
    // before a datagram, a bind or a connect, and gives it to UDP when it
    // differs from Udp.Broadcast (see NetInetApplyBroadcast).
    atomic_int             Broadcast;

    // The directions that NetInetSocketShutdown asked to close, as bits of
    // enum NetInetShutdown. Any thread sets bits here and then marks the socket
    // in ReadyMask. The worker takes them when it serves the socket.
    atomic_int             ShutdownRequests;

    // The listener of an incoming connection, as NetInetPackListener packs its
    // reference. The worker stores it before INCOMING. The caller compares it
    // to find the connections of a listener.
    atomic_uint_least64_t  Listener;

    // Worker only.
    enum NetInetPipeState  PipeState;
    // Udp is used by a datagram socket and Stream by a stream socket.
    NetInetUdp_t           Udp;
    NetInetStream_t        Stream;
} NetInetRecord_t;

struct NetInet {
    NetModuleServices_t   Services;
    NetInetConfig_t       Config;
    NetUdp_t*             Udp;
    NetTcp_t*             Tcp;
    NetInetHooks_t        Hooks;
    NetInetRecord_t*      Records;
    // An enum NetInetState, stored by the worker.
    atomic_int            State;
    atomic_uint_least64_t ReadyMask;
    atomic_uint_least64_t CreditMask;
    // Worker only.
    uint64_t              TakenMask;
    uint64_t              TakenCreditMask;
    uint64_t              WaitMask;
    uint64_t              NotifyMask;
    NetInetStats_t        Stats;
};

/**
 * @brief The bit of a socket in the masks of the layer.
 */
static inline uint64_t
NetInetBit(
    _In_ uint32_t slot)
{
    return 1ULL << slot;
}

/**
 * @brief Packs the reference of a listener into the value that
 * NetInetRecord_t.Listener holds.
 */
static inline uint64_t
NetInetPackListener(
    _In_ uint32_t slot,
    _In_ uint64_t generation)
{
    return (generation << NET_INET_LISTENER_SLOT_BITS) | slot;
}

/**
 * Implemented in inet.c.
 */

/**
 * @brief Resolves a socket reference to its open record. Any thread may call
 * this.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a missing argument or a slot out of
 *         range, or OS_ENOENT for a stale reference.
 */
oserr_t
NetInetResolveRecord(
    _In_  NetInet_t*                inet,
    _In_  const NetInetSocketRef_t* ref,
    _Out_ NetInetRecord_t**         recordOut);

/**
 * @brief Sets the bit of a socket in ReadyMask or CreditMask. The worker is only
 * woken when the bit was clear, since it has been woken for a bit that is set.
 * What the worker should find must be stored before this call. Any thread may
 * call this.
 */
void
NetInetMarkSocket(
    _In_ NetInet_t*             inet,
    _In_ atomic_uint_least64_t* mask,
    _In_ uint32_t               slot);

/**
 * @brief Marks the pipes of a socket broken, counts it and logs it with the key
 * of the socket. Does nothing for pipes that are broken already. Worker only.
 *
 * @param reason What the shared header of the pipe shows, for the log.
 */
void
NetInetBreakPipes(
    _In_ NetInet_t*       inet,
    _In_ NetInetRecord_t* record,
    _In_ const char*      reason);

/**
 * @brief Takes a free record for an incoming connection and gives it a new
 * generation and the starting values of a stream socket without pipes. The
 * record is in OPENING. The caller fills in the rest and stores INCOMING.
 * Worker only.
 *
 * @return The record, or NULL if every record is in use.
 */
NetInetRecord_t*
NetInetTakeIncomingRecord(
    _In_ NetInet_t* inet);

/**
 * @brief Clears the bits of a record in the masks and frees it. The socket
 * manager is not told. For the record of an incoming connection that never
 * became a socket. Worker only.
 */
void
NetInetReturnRecord(
    _In_ NetInet_t*       inet,
    _In_ NetInetRecord_t* record);

/**
 * @brief Gives the record of a socket back that nothing in the stack uses any
 * more. Frees it as NetInetReturnRecord does and then calls Released of the
 * socket manager. Worker only.
 */
void
NetInetFreeRecord(
    _In_ NetInet_t*       inet,
    _In_ NetInetRecord_t* record);

/**
 * @brief Tells if the shared header of a pipe still shows the capacity netd
 * gave it. The first mismatch marks the pipes of the socket broken and is
 * logged. Worker only.
 */
bool
NetInetPipeIsUsable(
    _In_ NetInet_t*           inet,
    _In_ NetInetRecord_t*     record,
    _In_ const NetInetPipe_t* pipe);

/**
 * Implemented in control.c.
 */

/**
 * @brief Opens the UDP socket of a socket if it has none yet. Worker only.
 *
 * @return OS_EOK, or the error of NetUdpSocketOpen, which is logged.
 */
oserr_t
NetInetEnsureUdpSocket(
    _In_ NetInet_t*       inet,
    _In_ NetInetRecord_t* record);

/**
 * @brief Applies the socket's pending broadcast setting to its underlying UDP
 * socket if the value changed since the last update. Requires an open UDP
 * socket. Costs one relaxed atomic load and comparison when unchanged. Worker
 * only.
 *
 * @return OS_EOK, or the logged error from NetUdpSocketSetBroadcast.
 */
oserr_t
NetInetApplyBroadcast(
    _In_ NetInet_t*       inet,
    _In_ NetInetRecord_t* record);

/**
 * @brief Publishes the addresses of the UDP socket of a socket, for
 * NetInetSocketGetAddress on other threads. Worker only.
 */
void
NetInetPublishAddresses(
    _In_ NetInet_t*       inet,
    _In_ NetInetRecord_t* record);

/**
 * @brief Stores the addresses of a port tuple where NetInetSocketGetAddress
 * reads them. A side without an address or port must be zero in the tuple, and
 * is then published as none. Worker only.
 */
void
NetInetStoreAddresses(
    _In_ NetInetRecord_t*      record,
    _In_ const NetPortTuple_t* tuple);

/**
 * @brief Ends the request of a socket. Stores the status where
 * NetInetSocketTakeResult finds it and reports it to the socket manager with
 * event. The result of a closed socket is dropped. Worker only.
 *
 * @param record A record whose request is QUEUED or PENDING.
 */
void
NetInetDeliverResult(
    _In_ NetInet_t*        inet,
    _In_ NetInetRecord_t*  record,
    _In_ oserr_t           status,
    _In_ enum NetInetEvent event);

/**
 * @brief Runs the request of a socket if one is QUEUED, and does nothing
 * otherwise. The result is delivered before this returns. Only the connect of a
 * stream socket can wait longer, for the end of its handshake. Worker only.
 *
 * @param record A record in NET_INET_RECORD_OPEN.
 */
void
NetInetRunRequest(
    _In_ NetInet_t*       inet,
    _In_ NetInetRecord_t* record,
    _In_ uint64_t         now);

/**
 * Implemented in send.c.
 */

/**
 * @brief Reads datagrams from the send pipe of one socket, at most SendBudget
 * of them, and hands them to UDP. A socket that may have more is marked
 * ready again. Worker only.
 */
void
NetInetSendFromPipe(
    _In_ NetInet_t* inet,
    _In_ uint32_t   slot,
    _In_ uint64_t   now);

/**
 * @brief Reports the end of a datagram that UDP took (NetUdpSendCompleted_t).
 * The context is the socket record. An error is stored for
 * NetInetSocketTakeError, except OS_EBUSY.
 */
void
NetInetOnSendCompleted(
    _In_ void*   context,
    _In_ oserr_t status);

/**
 * @brief Marks the sockets that wait for room in UDP ready again
 * (NetUdpRoom_t). The context is the layer.
 */
void
NetInetOnUdpRoom(
    _In_ void* context);

/**
 * Implemented in receive.c.
 */

/**
 * @brief Writes a received datagram into the receive pipe of a socket
 * (NetUdpReceive_t). The context is the socket record.
 */
void
NetInetOnReceive(
    _In_    void*                   context,
    _In_    uint64_t                now,
    _In_    NetPacketContext_t*     packets,
    _InOut_ NetPacketRef_t*         payload,
    _In_    const NetUdpDatagram_t* datagram);

/**
 * @brief Calls Notify with NET_INET_EVENT_RECEIVED once for every socket in
 * NotifyMask, and clears the mask. The layer calls it at the end of every pass
 * (NetModule_t.OnPassEnd). Worker only.
 */
void
NetInetNotifyReceived(
    _In_ NetInet_t* inet);

/**
 * Implemented in stream.c.
 */

/**
 * @brief Starts the request in the slot of a stream socket. A bind and a listen
 * end at once. A connect that TCP started returns OS_EINPROGRESS, and the end of
 * the handshake delivers its result later. Worker only.
 *
 * @return OS_EOK, OS_EINPROGRESS, OS_EINVALPARAMS for a socket whose
 *         connection failed, or the error of NetTcpSocketOpen,
 *         NetTcpSocketBind, NetTcpSocketListen or NetTcpSocketConnect.
 */
oserr_t
NetInetStreamStart(
    _In_ NetInet_t*       inet,
    _In_ NetInetRecord_t* record,
    _In_ uint64_t         now);

/**
 * @brief Tells TCP that the client made room in the receive pipe of a stream
 * socket, so it can tell the peer. Does nothing for a socket without a
 * connection. Worker only.
 *
 * @param record A record in NET_INET_RECORD_OPEN.
 */
void
NetInetStreamCredit(
    _In_ NetInet_t*       inet,
    _In_ NetInetRecord_t* record);

/**
 * @brief Drops a connection that the caller gave back, and frees its record.
 * Worker only.
 *
 * @param record A record in NET_INET_RECORD_REFUSED.
 */
void
NetInetStreamRefuse(
    _In_ NetInet_t*       inet,
    _In_ NetInetRecord_t* record);

/**
 * @brief Does the work of an open stream socket that was marked ready. First
 * gives TCP the pipes if it is an incoming connection. Then closes the
 * directions that the client shut down, and tells TCP that the send pipe has
 * bytes. Worker only.
 *
 * @param record A record that was in NET_INET_RECORD_OPEN when the worker
 *               started to serve it.
 */
void
NetInetStreamServe(
    _In_ NetInet_t*       inet,
    _In_ NetInetRecord_t* record,
    _In_ uint64_t         now);

/**
 * @brief Closes the TCP socket of a closed stream socket. Frees the record now
 * if TCP needs the pipes no more, and with NET_TCP_EVENT_RELEASED otherwise. An
 * incoming connection that TCP has no pipes for yet is refused, and a waiting
 * connect is given up. Does nothing for a TCP socket that was closed before.
 * Worker only.
 *
 * @param record A record in NET_INET_RECORD_CLOSING.
 */
void
NetInetStreamClose(
    _In_ NetInet_t*       inet,
    _In_ NetInetRecord_t* record,
    _In_ uint64_t         now);

/**
 * @brief Frees the closing stream sockets that wait for the end of their
 * connection. TCP was quiesced before the layer and never reports it. Worker
 * only.
 */
void
NetInetStreamQuiesce(
    _In_ NetInet_t* inet);

#ifdef NET_CORE_TEST_HOOKS
extern bool NetInetTestFailReceiveCopy;
// Runs in NetInetSocketNextIncoming after a connection of the listener was seen
// and before its record is taken.
extern void (*NetInetTestBeforeOffer)(void);
// Runs twice in NetInetSocketOpen: after a record was taken and before the first
// look at the state of the layer, and before the record is stored as OPEN.
extern void (*NetInetTestBeforeOpen)(void);
#endif

#endif //!__NETD_INET_INET_PRIVATE_H__
