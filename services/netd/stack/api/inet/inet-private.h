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
 *              release), pipe validation and the work source
 *   control.c  bind and connect through the operation engine, lazy UDP open,
 *              published addresses and socket options
 *   send.c     reading datagrams from send pipes and sending them with UDP
 *   receive.c  writing received datagrams into receive pipes, and the
 *              notifications for them
 *
 * Code outside the layer uses inet.h or inet-module.h and never this file.
 *
 * Threads. A socket record is taken by the thread that opens the socket, with
 * a compare and exchange of State from FREE to OPENING. That thread fills in
 * the setup fields and stores OPEN with release ordering. From then on the
 * setup fields only change again after the stack worker stored FREE in the
 * Released hook of the engine. The fields marked "worker only" are touched by
 * the stack worker alone, and only while State is OPEN. The others are
 * atomics, and each says who writes it.
 *
 * Masks. Every socket has bit (1 << slot) in four 64-bit masks of the layer.
 * ReadyMask says that a send pipe has datagrams: any thread sets a bit, and
 * the worker takes the whole mask with one exchange. TakenMask holds the
 * sockets the worker took and has not served yet. WaitMask holds the sockets
 * that wait for room in UDP, and NotifyMask the sockets whose receive pipe got
 * datagrams in this pass, until the end of the pass. The last three belong to
 * the worker.
 */

#ifndef __NETD_INET_INET_PRIVATE_H__
#define __NETD_INET_INET_PRIVATE_H__

#include "inet-module.h"
#include "../operations/operation.h"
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

/**
 * @brief Lifecycle state of one socket record: FREE -> OPENING -> OPEN -> FREE.
 * A record returns from OPENING to FREE if the operation engine rejects its
 * endpoint.
 */
enum NetInetRecordState {
    // No socket. NetInetSocketOpen can take the record.
    NET_INET_RECORD_FREE = 0,
    // NetInetSocketOpen reserved the record and is initializing it.
    NET_INET_RECORD_OPENING,
    // The socket exists (open or closing) until the engine's Released hook
    // frees the record.
    NET_INET_RECORD_OPEN
};

/**
 * @brief State of a socket's single pending bind or connect request.
 */
enum NetInetResultState {
    // No request is pending and no result is waiting to be collected.
    NET_INET_RESULT_IDLE = 0,
    // A request was submitted and has not finished yet.
    NET_INET_RESULT_WAITING,
    // The request finished. ResultRequestId and ResultStatus hold the result
    // until NetInetSocketTakeResult collects it.
    NET_INET_RESULT_READY
};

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
 * marked broken and ignored thereafter.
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
 * @brief One socket. See the header comment for who touches which field.
 */
typedef struct NetInetRecord {
    NetInet_t*             Inet;
    atomic_int             State;
    atomic_uint_least64_t  Generation;

    // Setup fields, written by the opener before it stores OPEN.
    enum NetInetSocketKind Kind;
    uint64_t               Key;
    NetOpEndpointRef_t     Endpoint;
    NetInetPipe_t          Send;
    NetInetPipe_t          Receive;

    // The result of the bind or connect. ResultState holds an
    // enum NetInetResultState. The caller moves it from IDLE to WAITING and
    // from READY back to IDLE. The worker writes the result and then stores
    // READY.
    atomic_int             ResultState;
    uint64_t               ResultRequestId;
    oserr_t                ResultStatus;

    // The last error of a datagram, written by the worker and taken by
    // NetInetSocketTakeError.
    atomic_int             LastError;

    // The addresses the worker publishes (see NetInetPublishAddresses), one
    // atomic per address. Each is packed as (address << 16) | port, and zero
    // means none. The worker stores them with release ordering, and readers
    // load them with acquire ordering.
    atomic_uint_least64_t  PublishedLocal;
    atomic_uint_least64_t  PublishedPeer;

    // The broadcast option (an enum NetInetBroadcast), stored by
    // NetInetSocketSetBroadcast on any thread. The worker loads it relaxed
    // before a datagram, a bind or a connect, and gives it to UDP when it
    // differs from Udp.Broadcast (see NetInetApplyBroadcast).
    atomic_int             Broadcast;

    // Worker only.
    enum NetInetPipeState  PipeState;
    NetInetUdp_t           Udp;
} NetInetRecord_t;

struct NetInet {
    NetModuleServices_t   Services;
    NetInetConfig_t       Config;
    NetUdp_t*             Udp;
    NetOpEngine_t*        Engine;
    NetInetHooks_t        Hooks;
    NetInetRecord_t*      Records;
    atomic_uint_least64_t ReadyMask;
    // Worker only.
    uint64_t              TakenMask;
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
 * @brief Start handler for NET_OP_BIND and NET_OP_CONNECT (NetOpStart_t).
 * Runs on the worker and completes synchronously with the UDP result.
 */
oserr_t
NetInetStartAddressOperation(
    _In_  void*                 context,
    _In_  uint64_t              now,
    _In_  const NetOperation_t* operation,
    _Out_ uint32_t*             transferredOut);

/**
 * @brief Deliver hook for completed bind and connect operations. Stores the
 * result in the socket record and notifies the socket manager. Runs on the
 * worker.
 */
oserr_t
NetInetOnOperationDelivered(
    _In_ void*                    context,
    _In_ const NetOpCompletion_t* completion);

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
 * The context is the socket record. The sockets that wait for room in UDP are
 * marked ready again.
 */
void
NetInetOnSendCompleted(
    _In_ void*    context,
    _In_ uint64_t cookie,
    _In_ oserr_t  status);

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
 * @brief Calls Notify once for every socket in NotifyMask, and clears the
 * mask. The layer calls it at the end of every pass (NetModule_t.OnPassEnd).
 * Worker only.
 */
void
NetInetNotifyReceived(
    _In_ NetInet_t* inet);

#ifdef NET_CORE_TEST_HOOKS
extern bool NetInetTestFailReceiveCopy;
#endif

#endif //!__NETD_INET_INET_PRIVATE_H__
