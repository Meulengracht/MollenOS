/**
 * MollenOS
 *
 * Copyright 2019, Philip Meulengracht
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
 * Network Manager (Internet domain)
 * - AF_INET datagram sockets on the Internet socket layer of the packet stack
 *   (stack/inet/inet.h). The stack worker reads the send pipe and writes the
 *   receive pipe of a socket itself, so no datagram passes through this file.
 * - This file opens and closes the stack side of a socket, answers bind and
 *   connect when the stack has run them, and answers the address and SO_ERROR
 *   calls.
 * - Everything here runs with the manager execution lock held, apart from the
 *   two hooks, which the stack worker calls. A hook only posts an event on
 *   the socket handle: IOSETIN for received datagrams, IOSETCTL for the result
 *   of a bind or connect and IOSETSYN for the release of the socket. The
 *   socket monitor hands the last two to DomainEvents. See
 *   docs/inet-sockets-design.md, stage 4, and docs/threading.md.
 */

//#define __TRACE

#include <ddk/utils.h>
#include <inet/internet.h>
#include <inet/socket.h>
#include <internal/_socket.h>
#include <inttypes.h>
#include <ioset.h>
#include <os/mollenos.h>
#include <os/notification_queue.h>
#include <os/shm.h>
#include <stdlib.h>
#include <string.h>

#include "../../stack/api/inet/inet.h"
#include "../manager.h"
#include "../socket.h"
#include "domains.h"

#include <sys_socket_service_server.h>

// Tracks whether the stack still holds references to a socket's pipes. Pipes
// and socket state may only be freed in INTERNET_SOCKET_RELEASED.
enum InternetSocketState {
    // The stack does not use the socket: before stack open succeeds, and after
    // the stack releases it (IOSETSYN).
    INTERNET_SOCKET_RELEASED = 0,
    // The socket is open in the stack.
    INTERNET_SOCKET_OPEN,
    // Close was requested in the stack, which still uses the pipes until it
    // posts IOSETSYN.
    INTERNET_SOCKET_CLOSING
};

// The bind or connect whose Gracht reply waits for the result of the stack.
enum InternetRequest {
    INTERNET_REQUEST_NONE = 0,
    INTERNET_REQUEST_BIND,
    INTERNET_REQUEST_CONNECT
};

/**
 * @brief The Internet domain record of one socket. Ref names the socket in the
 * stack while State is OPEN or CLOSING. Deferred holds the Gracht message of
 * the bind or connect that Request names, and RequestId is the ID the stack
 * returns with its result. NextRequestId gives each request its own ID.
 */
typedef struct SocketDomain {
    SocketDomainOps_t        Ops;
    enum InternetSocketState State;
    NetInetSocketRef_t       Ref;
    enum InternetRequest     Request;
    uint64_t                 RequestId;
    uint64_t                 NextRequestId;
    struct gracht_message*   Deferred;
} SocketDomain_t;

// The Internet socket layer of the stack. Set once by DomainInternetSetLayer
// and read with the manager execution lock held.
static NetInet_t* g_inet = NULL;

/**
 * The hooks of the layer. They run on the stack worker and must not block or
 * take the manager execution lock. The key is the handle ID of the socket.
 */

// Posts events on the handle of a socket. The kernel marks the handle under a
// spinlock and never sleeps. Only the ID of the handle is read.
static void
__PostEvents(
    _In_ uint64_t     key,
    _In_ unsigned int events)
{
    OSHandle_t handle = { .ID = (uuid_t)key };
    oserr_t    oserr;

    oserr = OSNotificationQueuePost(&handle, events);
    if (oserr != OS_EOK) {
        WARNING("[socket] [internet] posting 0x%x on socket %u failed: %u", events, handle.ID, oserr);
    }
}

static void
__OnStackEvent(
    _In_ void*             context,
    _In_ uint64_t          key,
    _In_ enum NetInetEvent event)
{
    _CRT_UNUSED(context);
    __PostEvents(key, event == NET_INET_EVENT_RECEIVED ? IOSETIN : IOSETCTL);
}

static void
__OnStackReleased(
    _In_ void*    context,
    _In_ uint64_t key)
{
    _CRT_UNUSED(context);
    __PostEvents(key, IOSETSYN);
}

/**
 * Bind and connect.
 */

// Answers the waiting bind or connect with status and frees its message.
static void
__FinishRequest(
    _In_ SocketDomain_t* domain,
    _In_ oserr_t         status)
{
    int result;

    if (domain->Request == INTERNET_REQUEST_BIND) {
        result = sys_socket_bind_response(domain->Deferred, status);
    } else {
        result = sys_socket_connect_response(domain->Deferred, status);
    }
    if (result != 0) {
        ERROR("[socket] [internet] the reply to request %" PRIu64 " failed: %i", domain->RequestId, result);
    }
    free(domain->Deferred);
    domain->Deferred = NULL;
    domain->Request = INTERNET_REQUEST_NONE;
}

// Hands a bind or a connect to the stack and keeps the message for the reply.
// The result cannot be handled before this returns, since the socket monitor
// needs the execution lock that the caller holds.
static oserr_t
__StartRequest(
    _In_ struct gracht_message* message,
    _In_ Socket_t*              socket,
    _In_ const struct sockaddr* address,
    _In_ enum InternetRequest   request)
{
    SocketDomain_t*        domain = socket->Domain;
    struct gracht_message* deferred;
    uint64_t               requestId;
    oserr_t                oserr;

    if (domain->State != INTERNET_SOCKET_OPEN) {
        return OS_ENOTCONNECTED;
    }

    // One bind or connect at a time. The stack refuses a second one as well.
    if (domain->Request != INTERNET_REQUEST_NONE) {
        return OS_EBUSY;
    }

    deferred = malloc(GRACHT_MESSAGE_DEFERRABLE_SIZE(message));
    if (deferred == NULL) {
        return OS_EOOM;
    }

    requestId = domain->NextRequestId++;
    if (request == INTERNET_REQUEST_BIND) {
        oserr = NetInetSocketBind(g_inet, &domain->Ref, requestId, address, address->sa_len);
    } else {
        oserr = NetInetSocketConnect(g_inet, &domain->Ref, requestId, address, address->sa_len);
    }
    if (oserr != OS_EOK) {
        free(deferred);
        return oserr;
    }

    gracht_server_defer_message(message, deferred);
    domain->Deferred = deferred;
    domain->Request = request;
    domain->RequestId = requestId;
    return OS_EOK;
}

static oserr_t
__InternetBind(
    _In_ struct gracht_message* message,
    _In_ Socket_t*              socket,
    _In_ const struct sockaddr* address)
{
    return __StartRequest(message, socket, address, INTERNET_REQUEST_BIND);
}

static oserr_t
__InternetConnect(
    _In_ struct gracht_message* message,
    _In_ Socket_t*              socket,
    _In_ const struct sockaddr* address)
{
    return __StartRequest(message, socket, address, INTERNET_REQUEST_CONNECT);
}

// Tells the clients of a connected socket that a send without an address goes
// to the peer. The worker reads the peer from the stack and ignores the
// destination of a packet, so the value only has to be valid. The handle ID
// of the socket itself is used.
static void
__PublishPeer(
    _In_ Socket_t* socket)
{
    struct OSSocketSendState* state = SHMBuffer(&socket->Send.SHM);

    if (state == NULL) {
        ERROR("[socket] [internet] the send pipe of socket %u is not mapped", socket->Handle.ID);
        return;
    }
    socket->Configuration.Connected = 1;
    atomic_store_explicit(&state->Peer, socket->Handle.ID, memory_order_release);
}

// IOSETCTL: the stack has a result for the waiting bind or connect.
static void
__HandleResult(
    _In_ Socket_t* socket)
{
    SocketDomain_t* domain = socket->Domain;
    uint64_t        requestId;
    oserr_t         status;
    oserr_t         oserr;

    // A close answers the waiting request itself, and the stack drops the
    // result. An event left over from it finds nothing to do.
    if (domain->State != INTERNET_SOCKET_OPEN || domain->Request == INTERNET_REQUEST_NONE) {
        return;
    }

    oserr = NetInetSocketTakeResult(g_inet, &domain->Ref, &requestId, &status);
    if (oserr == OS_ENOENT) {
        return;
    }
    if (oserr != OS_EOK) {
        ERROR("[socket] [internet] taking the result of socket %u failed: %u", socket->Handle.ID, oserr);
        return;
    }

    // The stack has one request of a socket at a time, so the IDs match. A
    // mismatch is a bug, and the client is still answered.
    if (requestId != domain->RequestId) {
        ERROR("[socket] [internet] socket %u got the result of request %" PRIu64 " for request %" PRIu64,
              socket->Handle.ID, requestId, domain->RequestId);
        status = OS_EUNKNOWN;
    }

    if (domain->Request == INTERNET_REQUEST_CONNECT) {
        socket->Configuration.Connecting = 0;
        if (status == OS_EOK) {
            __PublishPeer(socket);
        }
    } else if (status == OS_EOK) {
        socket->Configuration.Bound = 1;
    }
    __FinishRequest(domain, status);
}

// IOSETSYN: the stack no longer uses the socket or its pipes. A closing socket
// is destroyed now, which frees it. An open one was released because the
// stack stopped, which only the host tests do. It is freed by its final
// cleanup later.
static oserr_t
__HandleReleased(
    _In_ Socket_t* socket)
{
    SocketDomain_t* domain = socket->Domain;

    switch (domain->State) {
        case INTERNET_SOCKET_CLOSING:
            domain->State = INTERNET_SOCKET_RELEASED;
            return NetworkManagerSocketShutdown(socket->Handle.ID, SYS_CLOSE_OPTIONS_DESTROY);
        case INTERNET_SOCKET_OPEN:
            WARNING("[socket] [internet] the stack released open socket %u", socket->Handle.ID);
            domain->State = INTERNET_SOCKET_RELEASED;
            if (domain->Request != INTERNET_REQUEST_NONE) {
                __FinishRequest(domain, OS_ECONNABORTED);
            }
            return OS_EOK;
        default:
            ERROR("[socket] [internet] socket %u was released twice", socket->Handle.ID);
            return OS_EOK;
    }
}

// Runs on the socket monitor. IOSETSYN is handled last, since it may free the
// socket.
static oserr_t
__InternetEvents(
    _In_ Socket_t*    socket,
    _In_ unsigned int events)
{
    SocketDomain_t* domain = socket->Domain;
    oserr_t         oserr;

    if (events & IOSETCTL) {
        __HandleResult(socket);
    }

    // The client wrote datagrams into the send pipe. One call marks the socket
    // for the worker, however many datagrams there are. OS_ENOENT means that
    // the stack released the socket, and IOSETSYN is on its way.
    if ((events & IOSETOUT) && domain->State == INTERNET_SOCKET_OPEN) {
        oserr = NetInetSocketSendReady(g_inet, &domain->Ref);
        if (oserr != OS_EOK && oserr != OS_ENOENT) {
            ERROR("[socket] [internet] the send of socket %u failed: %u", socket->Handle.ID, oserr);
        }
    }

    if (events & IOSETSYN) {
        return __HandleReleased(socket);
    }
    return OS_EOK;
}

/**
 * Opening and closing.
 */

// Opens the socket in the stack. The manager calls it once the handle can get
// I/O set events, so the release of the socket is never missed.
static oserr_t
__InternetOpen(
    _In_ Socket_t* socket)
{
    SocketDomain_t* domain = socket->Domain;
    NetInetPipe_t   send = { .Stream = socket->Send.Stream, .Capacity = socket->Send.Capacity };
    NetInetPipe_t   receive = { .Stream = socket->Receive.Stream, .Capacity = socket->Receive.Capacity };
    oserr_t         oserr;

    if (socket->Type != SOCK_DGRAM) {
        return OS_ENOTSUPPORTED;
    }
    if (socket->Protocol != 0 && socket->Protocol != IPPROTO_UDP) {
        return OS_ENOTSUPPORTED;
    }

    // The engine client is 0 for every socket. Sockets can be shared between
    // processes, and the layer sets no limit per client.
    oserr = NetInetSocketOpen(g_inet, NET_INET_SOCKET_DATAGRAM, 0, socket->Handle.ID, &send, &receive, &domain->Ref);
    if (oserr == OS_EBUSY) {
        // Every socket record of the stack is in use (ENOBUFS).
        return OS_EBUFFER;
    }
    if (oserr != OS_EOK) {
        return oserr;
    }
    domain->State = INTERNET_SOCKET_OPEN;
    return OS_EOK;
}

// The stack keeps the address of a socket and drops it with the socket.
static void
__InternetFreeAddress(
    _In_ Socket_t* socket)
{
    _CRT_UNUSED(socket);
}

// Starts socket teardown once the final reference is gone. Answers any pending
// bind or connect with OS_ECONNABORTED because the stack discards its result.
// Returns OS_EINPROGRESS while the stack still uses the pipes.
static oserr_t
__InternetDisconnect(
    _In_ Socket_t* socket)
{
    SocketDomain_t* domain = socket->Domain;
    oserr_t         oserr;

    if (domain->Request != INTERNET_REQUEST_NONE) {
        __FinishRequest(domain, OS_ECONNABORTED);
    }

    switch (domain->State) {
        case INTERNET_SOCKET_RELEASED:
            return OS_EOK;
        case INTERNET_SOCKET_CLOSING:
            return OS_EINPROGRESS;
        default:
            break;
    }

    // OS_ENOENT: the stack released the socket already, and IOSETSYN is on
    // its way. Any other error leaves the stack with the pipes, so the socket
    // is kept, and a socket the stack never releases stays allocated.
    oserr = NetInetSocketClose(g_inet, &domain->Ref);
    if (oserr != OS_EOK && oserr != OS_ENOENT) {
        ERROR("[socket] [internet] closing socket %u in the stack failed: %u", socket->Handle.ID, oserr);
    }
    domain->State = INTERNET_SOCKET_CLOSING;
    return OS_EINPROGRESS;
}

static void
__InternetDestroy(
    _In_ SocketDomain_t* domain)
{
    if (domain->State != INTERNET_SOCKET_RELEASED) {
        ERROR("[socket] [internet] a socket that the stack still uses was freed");
    }
    free(domain->Deferred);
    free(domain);
}

/**
 * Addresses and options.
 */

static oserr_t
__InternetGetAddress(
    _In_ Socket_t*        socket,
    _In_ int              source,
    _In_ struct sockaddr* address)
{
    SocketDomain_t*         domain = socket->Domain;
    enum NetInetAddressKind kind;

    switch (source) {
        case SYS_ADDRESS_TYPE_THIS:
            kind = NET_INET_ADDRESS_LOCAL;
            break;
        case SYS_ADDRESS_TYPE_PEER:
            kind = NET_INET_ADDRESS_PEER;
            break;
        default:
            return OS_EINVALPARAMS;
    }
    if (domain->State != INTERNET_SOCKET_OPEN) {
        return OS_ENOTCONNECTED;
    }
    return NetInetSocketGetAddress(g_inet, &domain->Ref, kind, address);
}

// SO_ERROR reads and clears the last asynchronous stack error as an errno code.
// SO_BROADCAST returns 1 if broadcast sends are enabled and 0 otherwise.
static oserr_t
__InternetGetOption(
    _In_  Socket_t*    socket,
    _In_  int          protocol,
    _In_  unsigned int option,
    _In_  void*        data,
    _Out_ socklen_t*   lengthOut)
{
    SocketDomain_t*       domain = socket->Domain;
    enum NetInetBroadcast broadcast;
    oserr_t               error;
    oserr_t               oserr;
    int                   value;

    if (protocol != SOL_SOCKET || (option != SO_ERROR && option != SO_BROADCAST)) {
        return OS_ENOTSUPPORTED;
    }
    if (domain->State != INTERNET_SOCKET_OPEN) {
        return OS_ENOTCONNECTED;
    }

    if (option == SO_BROADCAST) {
        oserr = NetInetSocketGetBroadcast(g_inet, &domain->Ref, &broadcast);
        if (oserr != OS_EOK) {
            return oserr;
        }
        value = broadcast == NET_INET_BROADCAST_ALLOWED ? 1 : 0;
    } else {
        oserr = NetInetSocketTakeError(g_inet, &domain->Ref, &error);
        if (oserr != OS_EOK) {
            return oserr;
        }
        value = OsErrToErrNoCode(error);
    }
    memcpy(data, &value, sizeof(value));
    *lengthOut = sizeof(value);
    return OS_EOK;
}

// SO_BROADCAST enables sending to broadcast addresses for any nonzero int value
// and disables it for zero. When disabled, the stack rejects datagrams and
// connects to 255.255.255.255 or a directed subnet broadcast with
// OS_EPERMISSIONS (EACCES).
static oserr_t
__InternetSetOption(
    _In_ Socket_t*    socket,
    _In_ int          protocol,
    _In_ unsigned int option,
    _In_ const void*  data,
    _In_ socklen_t    length)
{
    SocketDomain_t* domain = socket->Domain;
    int             value;

    if (protocol != SOL_SOCKET || option != SO_BROADCAST) {
        return OS_ENOTSUPPORTED;
    }
    if (data == NULL || length < (socklen_t)sizeof(value)) {
        return OS_EINVALPARAMS;
    }
    if (domain->State != INTERNET_SOCKET_OPEN) {
        return OS_ENOTCONNECTED;
    }

    // The value may sit unaligned in the message, so it is copied out.
    memcpy(&value, data, sizeof(value));
    return NetInetSocketSetBroadcast(
        g_inet,
        &domain->Ref,
        value != 0 ? NET_INET_BROADCAST_ALLOWED : NET_INET_BROADCAST_DENIED
    );
}

/**
 * What an Internet socket does not support.
 */

static oserr_t
__InternetAccept(
    _In_ struct gracht_message* message,
    _In_ Socket_t*              socket)
{
    _CRT_UNUSED(message);
    _CRT_UNUSED(socket);
    return OS_ENOTSUPPORTED;
}

static oserr_t
__InternetPair(
    _In_ Socket_t* socket1,
    _In_ Socket_t* socket2)
{
    _CRT_UNUSED(socket1);
    _CRT_UNUSED(socket2);
    return OS_ENOTSUPPORTED;
}

// The socket monitor hands IOSETOUT to __InternetEvents, so the send queue of
// the manager never runs an Internet socket.
static oserr_t
__InternetSend(
    _In_ Socket_t* socket)
{
    _CRT_UNUSED(socket);
    return OS_ENOTSUPPORTED;
}

static oserr_t
__InternetReceive(
    _In_ Socket_t* socket)
{
    _CRT_UNUSED(socket);
    return OS_ENOTSUPPORTED;
}

oserr_t
DomainInternetSetLayer(
    _In_ struct NetInet* inet)
{
    NetInetHooks_t hooks = {
        .Context = NULL,
        .Notify = __OnStackEvent,
        .Released = __OnStackReleased
    };
    oserr_t oserr;

    if (inet == NULL) {
        return OS_EINVALPARAMS;
    }
    if (g_inet != NULL) {
        return OS_EEXISTS;
    }

    oserr = NetInetSetHooks(inet, &hooks);
    if (oserr != OS_EOK) {
        ERROR("[socket] [internet] setting the hooks of the stack failed: %u", oserr);
        return oserr;
    }
    g_inet = inet;
    return OS_EOK;
}

oserr_t
DomainInternetCreate(
    _In_  int              DomainType,
    _Out_ SocketDomain_t** DomainOut)
{
    SocketDomain_t* domain;

    // Only IPv4 is implemented in the stack. Builds without the stack runtime
    // (such as adapter acceptance tests) leave g_inet NULL.
    if (DomainType != AF_INET) {
        return OS_EAFNOSUPPORT;
    }
    if (g_inet == NULL) {
        return OS_ENOTSUPPORTED;
    }

    domain = calloc(1, sizeof(SocketDomain_t));
    if (domain == NULL) {
        return OS_EOOM;
    }

    // For an Internet socket the address step opens the socket in the stack,
    // which gives it its address 0.0.0.0:0. The manager runs it after the
    // handle has joined the socket set (IOSET_ADD), since the stack reports
    // the end of the socket on that handle.
    domain->Ops.AddressAllocate = __InternetOpen;
    domain->Ops.AddressFree     = __InternetFreeAddress;
    domain->Ops.Bind            = __InternetBind;
    domain->Ops.Connect         = __InternetConnect;
    domain->Ops.Disconnect      = __InternetDisconnect;
    domain->Ops.Accept          = __InternetAccept;
    domain->Ops.Send            = __InternetSend;
    domain->Ops.Receive         = __InternetReceive;
    domain->Ops.Pair            = __InternetPair;
    domain->Ops.GetAddress      = __InternetGetAddress;
    domain->Ops.Destroy         = __InternetDestroy;
    domain->Ops.Events          = __InternetEvents;
    domain->Ops.GetOption       = __InternetGetOption;
    domain->Ops.SetOption       = __InternetSetOption;
    domain->State               = INTERNET_SOCKET_RELEASED;
    domain->Request             = INTERNET_REQUEST_NONE;
    domain->NextRequestId       = 1;

    *DomainOut = domain;
    return OS_EOK;
}
