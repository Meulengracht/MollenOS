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
 * Control operations of the Internet socket layer: bind and connect through
 * the operation engine, lazy UDP socket open, published local and peer
 * addresses, and socket options (SO_BROADCAST and SO_ERROR).
 */

#include "inet-private.h"
#include <ddk/byteorder.h>
#include <ddk/utils.h>
#include <string.h>

// The offsets that inet-private.h names for struct sockaddr_in are checked
// against the C library, which only the target build has. The host tests
// build without it.
#ifdef __VALI__
#include <inet/internet.h>
#include <stddef.h>

_Static_assert(offsetof(struct sockaddr_in, sin_port) == offsetof(struct sockaddr, sa_data) + NET_INET_SOCKADDR_PORT,
               "the port of struct sockaddr_in is not where NET_INET_SOCKADDR_PORT says");
_Static_assert(offsetof(struct sockaddr_in, sin_addr) ==
               offsetof(struct sockaddr, sa_data) + NET_INET_SOCKADDR_ADDRESS,
               "the address of struct sockaddr_in is not where NET_INET_SOCKADDR_ADDRESS says");
_Static_assert(sizeof(struct sockaddr_in) == NET_INET_SOCKADDR_SIZE,
               "struct sockaddr_in is not NET_INET_SOCKADDR_SIZE bytes");
#endif

/**
 * Socket addresses.
 */

// Reads an AF_INET address in the layout of struct sockaddr_in. Returns
// OS_EOK, OS_EINVALPARAMS for an address too short to name a host, or
// OS_EAFNOSUPPORT for another family.
static oserr_t
__AddressFromSocket(
    _In_  const struct sockaddr* address,
    _In_  socklen_t              length,
    _Out_ NetAddress_t*          addressOut,
    _Out_ uint16_t*              portOut)
{
    const uint8_t* data = (const uint8_t*)address->sa_data;

    if (length < NET_INET_SOCKADDR_MIN) {
        return OS_EINVALPARAMS;
    }
    if (address->sa_family != AF_INET) {
        return OS_EAFNOSUPPORT;
    }
    *portOut = DDKReadBe16(&data[NET_INET_SOCKADDR_PORT]);
    NetAddressFromIpv4(&data[NET_INET_SOCKADDR_ADDRESS], addressOut);
    return OS_EOK;
}

// Writes an AF_INET address in the layout of struct sockaddr_in, from an
// address packed for publishing.
static void
__SocketFromPacked(
    _In_  uint64_t         packed,
    _Out_ struct sockaddr* addressOut)
{
    uint8_t* data = (uint8_t*)addressOut->sa_data;

    memset(addressOut, 0, NET_INET_SOCKADDR_SIZE);
    addressOut->sa_len = (uint8_t)NET_INET_SOCKADDR_SIZE;
    addressOut->sa_family = AF_INET;
    DDKWriteBe16(&data[NET_INET_SOCKADDR_PORT], (uint16_t)packed);
    DDKWriteBe32(&data[NET_INET_SOCKADDR_ADDRESS], (uint32_t)(packed >> 16));
}

// Packs an IPv4 address and a port into the value that is published. The
// side of a socket that is not bound or not connected is all zeros in the
// tuple of UDP, so it packs to zero. A bound side always has a port, so it
// never packs to zero.
static uint64_t
__Pack(
    _In_ const NetAddress_t* address,
    _In_ uint16_t            port)
{
    return ((uint64_t)DDKReadBe32(address->Bytes) << 16) | port;
}

void
NetInetPublishAddresses(
    _In_ NetInet_t*       inet,
    _In_ NetInetRecord_t* record)
{
    NetPortTuple_t tuple;
    oserr_t        oserr;

    oserr = NetUdpSocketGetTuple(inet->Udp, &record->Udp.Socket, &tuple);
    if (oserr != OS_EOK) {
        // The UDP socket of an open record is open, so this is a defect.
        ERROR("NET-INET: reading the addresses of socket %u failed: %u", (uint32_t)(record - inet->Records), oserr);
        return;
    }

    // Each address is one atomic, and a reader asks for one of them, so it
    // always sees a whole address. A bind or connect publishes here, in its
    // Start handler, before its result is stored with release ordering. A
    // caller that took the result therefore reads the new address.
    atomic_store_explicit(&record->PublishedLocal, __Pack(&tuple.LocalAddress, tuple.LocalPort),
                          memory_order_release);
    atomic_store_explicit(&record->PublishedPeer, __Pack(&tuple.RemoteAddress, tuple.RemotePort),
                          memory_order_release);
}

/**
 * UDP socket setup and options on the worker.
 */

oserr_t
NetInetEnsureUdpSocket(
    _In_ NetInet_t*       inet,
    _In_ NetInetRecord_t* record)
{
    NetUdpHandlers_t handlers = {
        .Context = record, .Receive = NetInetOnReceive, .SendCompleted = NetInetOnSendCompleted
    };
    oserr_t oserr;

    if (record->Udp.State == NET_INET_UDP_OPEN) {
        return OS_EOK;
    }
    oserr = NetUdpSocketOpen(inet->Udp, &handlers, &record->Udp.Socket);
    if (oserr != OS_EOK) {
        // UDP has a record for every socket of the layer and every closed one
        // with datagrams in flight, so only a quiesced module refuses.
        ERROR("NET-INET: opening the UDP socket of socket %u failed: %u", (uint32_t)(record - inet->Records), oserr);
        return oserr;
    }
    // New UDP sockets start with broadcast disabled.
    record->Udp.State = NET_INET_UDP_OPEN;
    record->Udp.Broadcast = NET_INET_BROADCAST_DENIED;
    return OS_EOK;
}

oserr_t
NetInetApplyBroadcast(
    _In_ NetInet_t*       inet,
    _In_ NetInetRecord_t* record)
{
    enum NetInetBroadcast wanted;
    oserr_t               oserr;

    // A relaxed load is enough. The client gets the reply to its setsockopt
    // before it writes a datagram, and the datagram reaches the worker
    // through the atomic exchange of the ready mask, after the store. A bind
    // or connect reaches it through the lock of the operation engine.
    wanted = (enum NetInetBroadcast)atomic_load_explicit(&record->Broadcast, memory_order_relaxed);
    if (wanted == record->Udp.Broadcast) {
        return OS_EOK;
    }

    oserr = NetUdpSocketSetBroadcast(
        inet->Udp,
        &record->Udp.Socket,
        wanted == NET_INET_BROADCAST_ALLOWED ? NET_UDP_BROADCAST_ALLOWED : NET_UDP_BROADCAST_DENIED
    );
    if (oserr != OS_EOK) {
        // The UDP socket of an open record exists, so this is a fault.
        ERROR("NET-INET: setting the broadcast option of socket %u failed: %u",
              (uint32_t)(record - inet->Records), oserr);
        return oserr;
    }
    record->Udp.Broadcast = wanted;
    return OS_EOK;
}

/**
 * Bind and connect through the operation engine.
 */

oserr_t
NetInetStartAddressOperation(
    _In_  void*                 context,
    _In_  uint64_t              now,
    _In_  const NetOperation_t* operation,
    _Out_ uint32_t*             transferredOut)
{
    NetInet_t*            inet = context;
    NetInetRecord_t*      record = &inet->Records[operation->EndpointKey];
    const NetOpAddress_t* address;
    oserr_t               oserr;

    *transferredOut = 0;
    oserr = NetInetEnsureUdpSocket(inet, record);
    if (oserr != OS_EOK) {
        return oserr;
    }
    // A connect to a broadcast address needs the option.
    oserr = NetInetApplyBroadcast(inet, record);
    if (oserr != OS_EOK) {
        return oserr;
    }

    if (operation->Request.Type == NET_OP_BIND) {
        address = &operation->Request.Data.Bind;
        oserr = NetUdpSocketBind(inet->Udp, &record->Udp.Socket, &address->Address, address->Port);
    } else {
        address = &operation->Request.Data.Connect;
        oserr = NetUdpSocketConnect(inet->Udp, &record->Udp.Socket, &address->Address, address->Port, now);
    }
    if (oserr == OS_EOK) {
        NetInetPublishAddresses(inet, record);
    }
    return oserr;
}

oserr_t
NetInetOnOperationDelivered(
    _In_ void*                    context,
    _In_ const NetOpCompletion_t* completion)
{
    NetInet_t*       inet = context;
    NetInetRecord_t* record = &inet->Records[completion->EndpointKey];

    record->ResultRequestId = completion->RequestId;
    record->ResultStatus = completion->Status;
    atomic_store_explicit(&record->ResultState, NET_INET_RESULT_READY, memory_order_release);
    if (inet->Hooks.Notify != NULL) {
        inet->Hooks.Notify(inet->Hooks.Context, record->Key, NET_INET_EVENT_RESULT);
    }
    return OS_EOK;
}

// Submits a bind or a connect for a socket. The result slot is taken first,
// so a second request is refused before it reaches the engine.
static oserr_t
__SubmitAddressOperation(
    _In_ NetInet_t*                inet,
    _In_ const NetInetSocketRef_t* ref,
    _In_ enum NetOpType            type,
    _In_ uint64_t                  requestId,
    _In_ const struct sockaddr*    address,
    _In_ socklen_t                 length)
{
    NetOpRequest_t   request = { .Type = type, .RequestId = requestId };
    NetInetRecord_t* record;
    NetOpAddress_t   value;
    NetOpRef_t       operation;
    int              expected = NET_INET_RESULT_IDLE;
    oserr_t          oserr;

    if (address == NULL) {
        return OS_EINVALPARAMS;
    }
    oserr = NetInetResolveRecord(inet, ref, &record);
    if (oserr != OS_EOK) {
        return oserr;
    }
    oserr = __AddressFromSocket(address, length, &value.Address, &value.Port);
    if (oserr != OS_EOK) {
        return oserr;
    }
    if (!atomic_compare_exchange_strong(&record->ResultState, &expected, NET_INET_RESULT_WAITING)) {
        return OS_EBUSY;
    }

    if (type == NET_OP_BIND) {
        request.Data.Bind = value;
    } else {
        request.Data.Connect = value;
    }
    oserr = NetOpSubmit(inet->Engine, &record->Endpoint, &request, &operation);
    if (oserr != OS_EOK) {
        // No completion follows a refused submit, so the slot is free again.
        atomic_store_explicit(&record->ResultState, NET_INET_RESULT_IDLE, memory_order_release);
        return oserr;
    }
    return OS_EOK;
}

oserr_t
NetInetSocketBind(
    _In_ NetInet_t*                inet,
    _In_ const NetInetSocketRef_t* ref,
    _In_ uint64_t                  requestId,
    _In_ const struct sockaddr*    address,
    _In_ socklen_t                 length)
{
    return __SubmitAddressOperation(inet, ref, NET_OP_BIND, requestId, address, length);
}

oserr_t
NetInetSocketConnect(
    _In_ NetInet_t*                inet,
    _In_ const NetInetSocketRef_t* ref,
    _In_ uint64_t                  requestId,
    _In_ const struct sockaddr*    address,
    _In_ socklen_t                 length)
{
    return __SubmitAddressOperation(inet, ref, NET_OP_CONNECT, requestId, address, length);
}

oserr_t
NetInetSocketTakeResult(
    _In_  NetInet_t*                inet,
    _In_  const NetInetSocketRef_t* ref,
    _Out_ uint64_t*                 requestIdOut,
    _Out_ oserr_t*                  statusOut)
{
    NetInetRecord_t* record;
    oserr_t          oserr;

    if (requestIdOut == NULL || statusOut == NULL) {
        return OS_EINVALPARAMS;
    }
    oserr = NetInetResolveRecord(inet, ref, &record);
    if (oserr != OS_EOK) {
        return oserr;
    }
    if (atomic_load_explicit(&record->ResultState, memory_order_acquire) != NET_INET_RESULT_READY) {
        return OS_ENOENT;
    }
    *requestIdOut = record->ResultRequestId;
    *statusOut = record->ResultStatus;
    atomic_store_explicit(&record->ResultState, NET_INET_RESULT_IDLE, memory_order_release);
    return OS_EOK;
}

/**
 * Addresses, options and asynchronous errors.
 */

oserr_t
NetInetSocketGetAddress(
    _In_  NetInet_t*                inet,
    _In_  const NetInetSocketRef_t* ref,
    _In_  enum NetInetAddressKind   kind,
    _Out_ struct sockaddr*          addressOut)
{
    NetInetRecord_t* record;
    uint64_t         packed;
    oserr_t          oserr;

    if (addressOut == NULL || (kind != NET_INET_ADDRESS_LOCAL && kind != NET_INET_ADDRESS_PEER)) {
        return OS_EINVALPARAMS;
    }
    oserr = NetInetResolveRecord(inet, ref, &record);
    if (oserr != OS_EOK) {
        return oserr;
    }

    if (kind == NET_INET_ADDRESS_PEER) {
        packed = atomic_load_explicit(&record->PublishedPeer, memory_order_acquire);
        if (packed == 0) {
            return OS_ENOTCONNECTED;
        }
    } else {
        packed = atomic_load_explicit(&record->PublishedLocal, memory_order_acquire);
    }
    __SocketFromPacked(packed, addressOut);
    return OS_EOK;
}

oserr_t
NetInetSocketSetBroadcast(
    _In_ NetInet_t*                inet,
    _In_ const NetInetSocketRef_t* ref,
    _In_ enum NetInetBroadcast     broadcast)
{
    NetInetRecord_t* record;
    oserr_t          oserr;

    if (broadcast != NET_INET_BROADCAST_DENIED && broadcast != NET_INET_BROADCAST_ALLOWED) {
        return OS_EINVALPARAMS;
    }
    oserr = NetInetResolveRecord(inet, ref, &record);
    if (oserr != OS_EOK) {
        return oserr;
    }
    atomic_store_explicit(&record->Broadcast, broadcast, memory_order_relaxed);
    return OS_EOK;
}

oserr_t
NetInetSocketGetBroadcast(
    _In_  NetInet_t*                inet,
    _In_  const NetInetSocketRef_t* ref,
    _Out_ enum NetInetBroadcast*    broadcastOut)
{
    NetInetRecord_t* record;
    oserr_t          oserr;

    if (broadcastOut == NULL) {
        return OS_EINVALPARAMS;
    }
    oserr = NetInetResolveRecord(inet, ref, &record);
    if (oserr != OS_EOK) {
        return oserr;
    }
    *broadcastOut = (enum NetInetBroadcast)atomic_load_explicit(&record->Broadcast, memory_order_relaxed);
    return OS_EOK;
}

oserr_t
NetInetSocketTakeError(
    _In_  NetInet_t*                inet,
    _In_  const NetInetSocketRef_t* ref,
    _Out_ oserr_t*                  errorOut)
{
    NetInetRecord_t* record;
    oserr_t          oserr;

    if (errorOut == NULL) {
        return OS_EINVALPARAMS;
    }
    oserr = NetInetResolveRecord(inet, ref, &record);
    if (oserr != OS_EOK) {
        return oserr;
    }
    *errorOut = (oserr_t)atomic_exchange(&record->LastError, OS_EOK);
    return OS_EOK;
}
