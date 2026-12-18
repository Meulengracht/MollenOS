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
 * Network Manager (Domain Handler)
 * - Contains the implementation of the socket domain type in the network
 *   manager. There a lot of different types of sockets, like internet, ipc
 *   and bluetooth to name the popular ones.
 */

//#define __TRACE

#include <os/handle.h>
#include <os/grants.h>
#include <os/notification_queue.h>
#include <os/services/net.h>
#include <os/shm.h>
#include <internal/_socket.h>
#include <ddk/utils.h>
#include <ds/list.h>
#include <inet/local.h>
#include <ioset.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#include "../socket.h"
#include "../manager.h"
#include "domains.h"
#include "validation.h"

#include <sys_socket_service_server.h>

typedef struct AddressRecord {
    element_t Header;
    Socket_t* Socket;
} AddressRecord_t;

typedef struct SocketDomain {
    SocketDomainOps_t Ops;
    uuid_t            ConnectedSocket;
    AddressRecord_t*  Record;
} SocketDomain_t;

typedef struct ConnectionRequest {
    element_t             Header;
    uuid_t                SourceSocketHandle;
    struct gracht_message Response[];
} ConnectionRequest_t;

typedef struct AcceptRequest {
    element_t             Header;
    struct gracht_message Response[];
} AcceptRequest_t;

// Hold the manager socket execution lock for address lookups and destruction.
// Socket pointers from these lookups are valid only until the operation ends.
// TODO: should be hashtable
static list_t AddressRegister = LIST_INIT_CMP(list_cmp_string);

static oserr_t HandleInvalidType(Socket_t*);
static oserr_t HandleSocketStreamData(Socket_t*);
static oserr_t HandleSocketPacketData(Socket_t*);

typedef oserr_t (*LocalTypeHandler)(Socket_t*);
static LocalTypeHandler LocalTypeHandlers[6] = {
    HandleInvalidType,
    HandleSocketStreamData, // SOCK_STREAM
    HandleSocketPacketData, // SOCK_DGRAM
    HandleSocketPacketData, // SOCK_RAW
    HandleSocketPacketData, // SOCK_RDM
    HandleSocketStreamData  // SOCK_SEQPACKET
};

static Socket_t*
GetSocketFromAddress(
    _In_ const struct sockaddr* Address)
{
    AddressRecord_t* Record;
    element_t*       Element = list_find(&AddressRegister, (void*)&Address->sa_data[0]);
    if (!Element) {
        return NULL;
    }
    
    Record = Element->value;
    return Record->Socket;
}

static oserr_t
HandleInvalidType(
    _In_ Socket_t* Socket)
{
    ERROR("[socket] [local] HandleInvalidType() send packet");
    return OS_ENOTSUPPORTED;
}

static oserr_t
DomainLocalGetAddress(
    _In_ Socket_t*        socket,
    _In_ int              source,
    _In_ struct sockaddr* address)
{
    struct sockaddr_lc* lcAddress = (struct sockaddr_lc*)address;
    AddressRecord_t*    record    = socket->Domain->Record;

    lcAddress->slc_len    = sizeof(struct sockaddr_lc);
    lcAddress->slc_family = AF_LOCAL;
    
    switch (source) {
        case SYS_ADDRESS_TYPE_THIS: {
            if (!record) {
                return OS_ENOENT;
            }
            size_t length = strnlen((const char*)record->Header.key, sizeof(lcAddress->slc_addr));
            if (length == sizeof(lcAddress->slc_addr)) {
                return OS_EINVALPARAMS;
            }
            memset(lcAddress->slc_addr, 0, sizeof(lcAddress->slc_addr));
            memcpy(lcAddress->slc_addr, record->Header.key, length);
            return OS_EOK;
        } break;
        
        case SYS_ADDRESS_TYPE_PEER: {
            Socket_t* peerSocket = NetworkManagerSocketGetUnsafe(socket->Domain->ConnectedSocket);
            if (!peerSocket) {
                return OS_ENOENT;
            }
            return DomainLocalGetAddress(peerSocket,
                                         SYS_ADDRESS_TYPE_THIS,
                                         address);
        } break;

        default:
            break;
    }
    return OS_EINVALPARAMS;
}

static oserr_t
HandleSocketStreamData(
    _In_ Socket_t* socket)
{
    int             DoRead       = 1;
    streambuffer_t* SourceStream = GetSocketSendStream(socket);
    streambuffer_t* TargetStream;
    Socket_t*       TargetSocket;
    size_t          BytesRead;
    size_t          BytesWritten;
    char            TemporaryBuffer[1024];
    void*           StoredBuffer;
    TRACE("[socket] [local] [send_stream]");
    
    TargetSocket = NetworkManagerSocketGetUnsafe(socket->Domain->ConnectedSocket);
    if (!TargetSocket) {
        TRACE("[socket] [local] [send_stream] target socket %u was not found",
            LODWORD(socket->Domain->ConnectedSocket));
        return OS_ENOENT;
    }
    
    TargetStream = GetSocketRecvStream(TargetSocket);
    BytesRead    = SocketGetQueuedPacket(socket, &StoredBuffer);
    if (BytesRead) {
        memcpy(&TemporaryBuffer, StoredBuffer, BytesRead);
        free(StoredBuffer);
        DoRead = 0;
    }
    for (int budget = 0; budget < NETWORK_MANAGER_SEND_BUDGET; budget++) {
        if (DoRead) {
            BytesRead = streambuffer_stream_in(
                    SourceStream,
                    &TemporaryBuffer[0],
                    sizeof(TemporaryBuffer),
                    &(streambuffer_rw_options_t) {
                        .flags = STREAMBUFFER_NO_BLOCK | STREAMBUFFER_ALLOW_PARTIAL,
                        .async_context = NULL,
                        .deadline = NULL
                    }
            );
            TRACE("[socket] [local] [send_stream] read %" PRIuIN " bytes from source", BytesRead);
            if (!BytesRead) {
                // This can happen if the first event or last event got out of sync
                // we handle this by ignoring the event and just returning. Do not mark
                // anything
                break;
            }
        }
        DoRead = 1;
        
        BytesWritten = streambuffer_stream_out(
                TargetStream,
                &TemporaryBuffer[0],
                BytesRead,
                &(streambuffer_rw_options_t) {
                    .flags = STREAMBUFFER_NO_BLOCK | STREAMBUFFER_ALLOW_PARTIAL,
                    .async_context = NULL,
                    .deadline = NULL
                }
        );
        TRACE("[socket] [local] [send_stream] wrote %" PRIuIN " bytes to target", BytesWritten);
        if (BytesWritten < BytesRead) {
            StoredBuffer = malloc(BytesRead - BytesWritten);
            if (!StoredBuffer) {
                OSNotificationQueuePost(&TargetSocket->Handle, IOSETIN);
                return OS_EOOM;
            }
            
            memcpy(StoredBuffer, &TemporaryBuffer[BytesWritten], BytesRead - BytesWritten);
            SocketSetQueuedPacket(socket, StoredBuffer, BytesRead - BytesWritten);
            NetworkManagerSocketWaitForCredit(socket, TargetSocket);
            OSNotificationQueuePost(&TargetSocket->Handle, IOSETIN);
            return OS_EOK;
        }
        
        if (budget + 1 == NETWORK_MANAGER_SEND_BUDGET) {
            OSNotificationQueuePost(&TargetSocket->Handle, IOSETIN);
            return OS_EINPROGRESS;
        }
    }
    OSNotificationQueuePost(&TargetSocket->Handle, IOSETIN);
    return OS_EOK;
}

static Socket_t*
ProcessSocketPacket(
    _In_ void*     PacketData,
    _In_ size_t    PacketLength)
{
    struct packethdr* Packet  = (struct packethdr*)PacketData;
    uint8_t*          Pointer = (uint8_t*)PacketData;
    Socket_t*         TargetSocket;
    struct sockaddr*  Address;
    TRACE("[socket] [local] [process_packet]");

    if (PacketLength < sizeof(*Packet) || Packet->addresslen < 0 ||
        Packet->controllen < 0 || Packet->payloadlen < 0) {
        return NULL;
    }
    size_t remaining = PacketLength - sizeof(*Packet);
    if ((uintmax_t)Packet->addresslen > remaining) {
        return NULL;
    }
    remaining -= (size_t)Packet->addresslen;
    if ((uintmax_t)Packet->controllen > remaining ||
        (uintmax_t)Packet->payloadlen != remaining - (size_t)Packet->controllen) {
        return NULL;
    }

    Pointer += sizeof(*Packet);
    if (Packet->addresslen) {
        Address = (struct sockaddr*)Pointer;
        if (ValidateLocalAddress(Address, (size_t)Packet->addresslen) != OS_EOK) {
            return NULL;
        }
        TargetSocket = GetSocketFromAddress(Address);
    } else {
        // The sender snapshots the shared peer when it queues the packet.
        // A later connect must not change this packet's destination.
        TargetSocket = NetworkManagerSocketGetUnsafe(Packet->destination);
    }

    // The destination comes from the client and may name any socket. Only a
    // local socket may be written here. The stack worker is the only writer
    // of the receive pipe of an Internet socket.
    if (TargetSocket != NULL && TargetSocket->DomainType != AF_LOCAL) {
        return NULL;
    }
    return TargetSocket;
}

static oserr_t
HandleSocketPacketData(
    _In_ Socket_t* Socket)
{
    streambuffer_t*           sourceStream = GetSocketSendStream(Socket);
    Socket_t*                 targetSocket;
    void*                     buffer;
    size_t                    bytesRead;
    int                       doRead = 1;
    streambuffer_packet_ctx_t packetCtx;
    TRACE("[socket] [local] [send_packet]");

    bytesRead = SocketGetQueuedPacket(Socket, &buffer);
    if (bytesRead) {
        doRead = 0;
    }
    
    for (int budget = 0; budget < NETWORK_MANAGER_SEND_BUDGET; budget++) {
        if (doRead) {
            bytesRead = streambuffer_read_packet_start(
                    sourceStream,
                    &(streambuffer_rw_options_t) {
                        .flags = STREAMBUFFER_NO_BLOCK,
                        .async_context = NULL,
                        .deadline = NULL
                    },
                    &packetCtx
            );
            if (!bytesRead) {
                TRACE("[socket] [local] [send_packet] no bytes read from stream");
                return OS_EOK;
            }

            // Read the entire packet in one go, then process the data. Due to possible
            // alterations in the data, like having to add an address that was not provided
            // we would like to allocate extra space for the address
            buffer = malloc(bytesRead + sizeof(struct sockaddr_lc));
            if (!buffer) {
                ERROR("[socket] [local] [send_packet] out of memory, failed to allocate buffer");
                return OS_EOOM;
            }
            
            streambuffer_read_packet_data(buffer, bytesRead, &packetCtx);
            streambuffer_read_packet_end(&packetCtx);
        }
        else {
            doRead = 1;
        }

        targetSocket = ProcessSocketPacket(buffer, bytesRead);
        if (targetSocket) {
            struct packethdr* packet = buffer;
            struct sockaddr_lc sourceAddress = {0};
            size_t outputLength = bytesRead - (size_t)packet->addresslen + sizeof(sourceAddress);
            if (DomainLocalGetAddress(Socket, SYS_ADDRESS_TYPE_THIS,
                    (struct sockaddr*)&sourceAddress) != OS_EOK) {
                free(buffer);
                return OS_EINVALPARAMS;
            }
            streambuffer_t* TargetStream = GetSocketRecvStream(targetSocket);
            size_t          BytesWritten = streambuffer_write_packet_start(
                    TargetStream,
                    outputLength,
                    &(streambuffer_rw_options_t) {
                            .flags = STREAMBUFFER_NO_BLOCK,
                            .async_context = NULL,
                            .deadline = NULL
                    },
                    &packetCtx
            );
            if (!BytesWritten) {
                WARNING("[socket] [local] [send_packet] ran out of space in target stream, requested %" PRIuIN, bytesRead);
                SocketSetQueuedPacket(Socket, buffer, bytesRead);
                NetworkManagerSocketWaitForCredit(Socket, targetSocket);
                return OS_EOK;
            }
            
            // Reserve space before replacing the address. If the packet must
            // wait, we still need its destination address for the next attempt.
            uint8_t* address = (uint8_t*)buffer + sizeof(*packet);
            memmove(address + sizeof(sourceAddress), address + packet->addresslen,
                    bytesRead - sizeof(*packet) - (size_t)packet->addresslen);
            memcpy(address, &sourceAddress, sizeof(sourceAddress));
            packet->addresslen = sizeof(sourceAddress);
            packet->destination = UUID_INVALID;
            streambuffer_write_packet_data(buffer, outputLength, &packetCtx);
            streambuffer_write_packet_end(&packetCtx);
            OSNotificationQueuePost(&targetSocket->Handle, IOSETIN);
        }
        else {
            WARNING("[socket] [local] [send_packet] target was not found");
        }
        free(buffer);
    }
    return OS_EINPROGRESS;
}

static oserr_t
DomainLocalSend(
    _In_ Socket_t* Socket)
{
    TRACE("[socket] [local] [send]");
    if (Socket->Type < SOCK_STREAM || Socket->Type > SOCK_SEQPACKET) {
        return OS_EINVALPARAMS;
    }
    return LocalTypeHandlers[Socket->Type](Socket);
}

static oserr_t
DomainLocalReceive(
    _In_ Socket_t* Socket)
{
    TRACE("DomainLocalReceive()");
    return OS_ENOTSUPPORTED;
}

static void
__SetConnectedSocket(
    _In_ Socket_t* socket,
    _In_ uuid_t    peer)
{
    struct OSSocketSendState* state = SHMBuffer(&socket->Send.SHM);

    // Hold the manager execution lock and keep the send mapping valid while
    // publishing a peer change to every process attached to this socket.
    socket->Domain->ConnectedSocket = peer;
    socket->Configuration.Connected = peer != UUID_INVALID;
    atomic_store_explicit(&state->Peer, peer, memory_order_release);
}

static oserr_t
DomainLocalPair(
    _In_ Socket_t* Socket1,
    _In_ Socket_t* Socket2)
{
    __SetConnectedSocket(Socket1, (uuid_t)(uintptr_t)Socket2->Header.key);
    __SetConnectedSocket(Socket2, (uuid_t)(uintptr_t)Socket1->Header.key);
    return OS_EOK;
}

static oserr_t
DomainLocalAllocateAddress(
    _In_ Socket_t* Socket)
{
    AddressRecord_t* Record;
    char             AddressBuffer[16];
    TRACE("[socket] [local] allocate address 0x%" PRIxIN " [%u]", 
        Socket, (uuid_t)(uintptr_t)Socket->Header.key);
    
    if (Socket->Domain->Record) {
        ERROR("[socket] [local] domain address 0x%" PRIxIN " already registered",
            Socket->Domain->Record);
        return OS_EEXISTS;
    }
    
    Record = malloc(sizeof(AddressRecord_t));
    if (!Record) {
        return OS_EOOM;
    }
    
    // Create a new address of the form /lc/{id}
    sprintf(&AddressBuffer[0], "/lc/%u", (uuid_t)(uintptr_t)Socket->Header.key);
    TRACE("[socket] [local] address created %s", &AddressBuffer[0]);
    if (list_find(&AddressRegister, &AddressBuffer[0]) != NULL) {
        ERROR("[socket] [local] address %s exists in register", &AddressBuffer[0]);
        free(Record);
        return OS_EEXISTS;
    }
    
    ELEMENT_INIT(&Record->Header, strdup(&AddressBuffer[0]), Record);
    Record->Socket = Socket;
    Socket->Domain->Record = Record;
    list_append(&AddressRegister, &Record->Header);
    return OS_EOK;
}

static void
DestroyAddressRecord(
    _In_ AddressRecord_t* Record)
{
    TRACE("DestroyAddressRecord()");
    list_remove(&AddressRegister, &Record->Header);
    free(Record->Header.key);
    free(Record);
}

static void
DomainLocalFreeAddress(
    _In_ Socket_t* Socket)
{
    TRACE("DomainLocalFreeAddress()");
    if (Socket->Domain->Record) {
        DestroyAddressRecord(Socket->Domain->Record);
        Socket->Domain->Record = NULL;
    }
}

// On success the bind is answered here, and on failure by the caller.
static oserr_t
DomainLocalBind(
    _In_ struct gracht_message* message,
    _In_ Socket_t*              Socket,
    _In_ const struct sockaddr* Address)
{
    char* PreviousBuffer;
    char* newAddress;
    
    TRACE("[domain] [local] [bind] %s", &Address->sa_data[0]);
    if (ValidateLocalAddress(Address, Address->sa_len) != OS_EOK) {
        return OS_EINVALPARAMS;
    }
    
    if (!Socket->Domain->Record) {
        ERROR("[domain] [local] [bind] no record");
        return OS_EUNKNOWN; // Should not happen tho
    }
    
    if (list_find(&AddressRegister, (void*)&Address->sa_data[0]) != NULL) {
        ERROR("[domain] [local] [bind] address already bound");
        return OS_EEXISTS;
    }
    
    // Update key
    newAddress = strdup(&Address->sa_data[0]);
    if (newAddress == NULL) {
        return OS_EOOM;
    }
    PreviousBuffer = (char*)Socket->Domain->Record->Header.key;
    Socket->Domain->Record->Header.key = newAddress;
    free(PreviousBuffer);
    
    Socket->Configuration.Bound = 1;
    if (sys_socket_bind_response(message, OS_EOK) != 0) {
        ERROR("[domain] [local] [bind] the reply to socket %u failed", Socket->Handle.ID);
    }
    return OS_EOK;
}

static ConnectionRequest_t*
CreateConnectionRequest(
        _In_ uuid_t                 sourceSocketHandle,
        _In_ struct gracht_message* message)
{
    ConnectionRequest_t* request = malloc(sizeof(ConnectionRequest_t) + GRACHT_MESSAGE_DEFERRABLE_SIZE(message));
    if (!request) {
        return NULL;
    }
    
    ELEMENT_INIT(&request->Header, 0, request);
    request->SourceSocketHandle = sourceSocketHandle;
    gracht_server_defer_message(message, &request->Response[0]);
    return request;
}

static AcceptRequest_t*
CreateAcceptRequest(
    _In_ struct gracht_message* message)
{
    AcceptRequest_t* request = malloc(sizeof(AcceptRequest_t) + GRACHT_MESSAGE_DEFERRABLE_SIZE(message));
    if (!request) {
        return NULL;
    }
    
    ELEMENT_INIT(&request->Header, 0, request);
    gracht_server_defer_message(message, &request->Response[0]);
    return request;
}

static void
AcceptConnectionRequest(
    _In_ struct gracht_message* acceptMessage,
    _In_ Socket_t*              connectSocket,
    _In_ struct gracht_message* connectMessage)
{
    uuid_t                  handle = UUID_INVALID;
    struct sys_grant_token  reference = { 0 };
    struct sys_socket_info  info = { 0 };
    struct sys_shm_transfer recvBuffer = { 0 };
    struct sys_shm_transfer sendBuffer = { 0 };
    struct sockaddr_storage address = {0};
    oserr_t                 status;
    
    TRACE("[net_manager] [accept_request]");
    
    // Get address of the connector socket
    DomainLocalGetAddress(connectSocket, SYS_ADDRESS_TYPE_THIS, (struct sockaddr*)&address);
    
    // Create a new socket for the acceptor. This socket will be paired with
    // the connector socket.
    status = NetworkManagerSocketCreate(
        connectSocket->DomainType,
        connectSocket->Type,
        connectSocket->Protocol,
        &handle,
        &recvBuffer,
        &sendBuffer
    );
    if (status == OS_EOK) {
        status = NetworkManagerSocketPair(handle, (uuid_t)(uintptr_t)connectSocket->Header.key);
        if (status != OS_EOK) {
            NetworkManagerSocketShutdown(handle, SYS_CLOSE_OPTIONS_DESTROY);
        }

        status = NetworkManagerSocketExport(acceptMessage, handle, &reference, &info);
        if (status != OS_EOK) {
            NetworkManagerSocketShutdown(handle, SYS_CLOSE_OPTIONS_DESTROY);
        }
    }

    // Reply to the connector (the thread that called connect())
    sys_socket_connect_response(connectMessage, status);
    
    // Reply to the accepter (the thread that called accept())
    if (sys_socket_accept_response(
        acceptMessage,
        status,
        (uint8_t*)&address,
        status == OS_EOK ? address.__ss_len : 0,
        &reference,
        &info
    ) != 0 && status == OS_EOK) {
        // Match create: failed delivery must cancel the initial token without
        // closing a reference which the client may already have imported.
        (void)OSGrantTokenRevoke(reference.export_id);
    }
}

static oserr_t
HandleLocalConnectionRequest(
    _In_ struct gracht_message* message,
    _In_ Socket_t*              sourceSocket,
    _In_ Socket_t*              targetSocket)
{
    ConnectionRequest_t* connectionRequest;
    AcceptRequest_t*     acceptRequest;
    element_t*           element;
    
    TRACE("[domain] [local] [handle_connect] %u => %u",
        LODWORD(sourceSocket->Header.key), LODWORD(targetSocket->Header.key));
    
    // Check for active accept requests, otherwise we need to queue it up. If the backlog
    // is full, we need to reject the connection request.
    mtx_lock(&targetSocket->SyncObject);
    element = queue_pop(&targetSocket->AcceptRequests);
    if (!element) {
        TRACE("[domain] [local] [handle_connect] creating request");
        connectionRequest = CreateConnectionRequest((uuid_t)(uintptr_t)sourceSocket->Header.key, message);
        if (!connectionRequest) {
            mtx_unlock(&targetSocket->SyncObject);
            ERROR("[domain] [local] [handle_connect] failed to allocate memory for connection request");
            return OS_EOOM;
        }
        
        // TODO If the backlog is full, reject
        // return OsConnectionRefused
        queue_push(&targetSocket->ConnectionRequests, &connectionRequest->Header);
        OSNotificationQueuePost(&targetSocket->Handle, IOSETCTL);
    }
    mtx_unlock(&targetSocket->SyncObject);
    
    // Handle the accept request we popped earlier here, this means someone
    // has called accept() on the socket and is actively waiting
    if (element) {
        acceptRequest = element->value;
        AcceptConnectionRequest(&acceptRequest->Response[0], sourceSocket, message);
        free(acceptRequest);
    }
    return OS_EOK;
}

static oserr_t
DomainLocalConnect(
    _In_ struct gracht_message* message,
    _In_ Socket_t*              socket,
    _In_ const struct sockaddr* address)
{
    Socket_t* target;

    if (ValidateLocalAddress(address, address->sa_len) != OS_EOK) {
        return OS_EINVALPARAMS;
    }

    target = GetSocketFromAddress(address);
    TRACE("[domain] [local] [connect] %s", &address->sa_data[0]);
    
    if (!target) {
        TRACE("[domain] [local] [connect] %s did not exist", &address->sa_data[0]);
        return OS_EHOSTUNREACHABLE;
    }
    
    if (socket->Type != target->Type) {
        TRACE("[domain] [local] [connect] target is valid, but protocol was invalid source (%i, %i, %i) != target (%i, %i, %i)",
            socket->DomainType, socket->Type, socket->Protocol, target->DomainType, target->Type, target->Protocol);
        return OS_EPROTOCOL;
    }
    
    if (socket->Type == SOCK_STREAM || socket->Type == SOCK_SEQPACKET) {
        return HandleLocalConnectionRequest(message, socket, target);
    }
    else {
        socket->Configuration.Connecting = 0;
        __SetConnectedSocket(socket, (uuid_t)(uintptr_t)target->Header.key);
        sys_socket_connect_response(message, OS_EOK);
        return OS_EOK;
    }
}

static oserr_t
DomainLocalDisconnect(
    _In_ Socket_t* socket)
{
    Socket_t*            peerSocket;
    oserr_t              oserr = OS_ENOTCONNECTED;
    element_t*           element;
    ConnectionRequest_t* connection;
    AcceptRequest_t*     accept;

    peerSocket = NetworkManagerSocketGetUnsafe(socket->Domain->ConnectedSocket);
    TRACE("[domain] [local] [disconnect] %u => %u", LODWORD(socket->Header.key),
        LODWORD(socket->Domain->ConnectedSocket));

    // Final-reference cleanup can be caused by process exit. Deferred replies
    // must be completed and freed even when the application never called close.
    while ((element = queue_pop(&socket->ConnectionRequests)) != NULL) {
        connection = element->value;
        sys_socket_connect_response(&connection->Response[0], OS_ECONNABORTED);
        free(connection);
    }

    while ((element = queue_pop(&socket->AcceptRequests)) != NULL) {
        accept = element->value;
        sys_socket_accept_response(&accept->Response[0], OS_ECONNABORTED, NULL, 0,
            &(struct sys_grant_token){ 0 }, &(struct sys_socket_info){ 0 });
        free(accept);
    }
    
    // Send a disconnect request if socket was valid
    if (peerSocket && peerSocket->Domain->ConnectedSocket == (uuid_t)(uintptr_t)socket->Header.key) {
        // disconnect peer-socket as-well, and notify them of the disconnect
        __SetConnectedSocket(peerSocket, UUID_INVALID);
        OSNotificationQueuePost(&peerSocket->Handle, IOSETCTL);
        oserr = OS_EOK;
    }

    // update our stats
    __SetConnectedSocket(socket, UUID_INVALID);
    return oserr;
}

static oserr_t
DomainLocalAccept(
    _In_ struct gracht_message* message,
    _In_ Socket_t*              socket)
{
    Socket_t*            connectSocket;
    ConnectionRequest_t* connectionRequest;
    AcceptRequest_t*     acceptRequest;
    element_t*           element;
    oserr_t           status = OS_EOK;
    TRACE("[domain] [local] [accept] %u", LODWORD(socket->Header.key));
    
    // Check if there is any requests available
    mtx_lock(&socket->SyncObject);
    element = queue_pop(&socket->ConnectionRequests);
    if (element) {
        mtx_unlock(&socket->SyncObject);
        connectionRequest = element->value;
        
        // Lookup the socket handle, to check if it is still valid
        connectSocket = NetworkManagerSocketGetUnsafe(connectionRequest->SourceSocketHandle);
        if (connectSocket) {
            AcceptConnectionRequest(message, connectSocket,
                &connectionRequest->Response[0]);
        }
        else {
            status = OS_ECONNABORTED;
        }
        free(connectionRequest);
    }
    else {
        // Only wait if configured to blocking, otherwise return OsBusy ish
        if (socket->Configuration.Blocking) {
            acceptRequest = CreateAcceptRequest(message);
            if (acceptRequest) {
                queue_push(&socket->AcceptRequests, &acceptRequest->Header);
            }
            else {
                status = OS_EOOM;
            }
        }
        else {
            status = OS_EBUSY; // TODO: OsTryAgain
        }
        mtx_unlock(&socket->SyncObject);
    }
    return status;
}

static void
RejectConnectionRequest(
    _In_ element_t* Element,
    _In_ void*      Context)
{
    
}

static void
RejectAcceptRequest(
    _In_ element_t* Element,
    _In_ void*      Context)
{
    
}

static void
DomainLocalDestroy(
    _In_ SocketDomain_t* Domain)
{
    TRACE("DomainLocalDestroy()");
    
    // Go through connection requests and reject them
    //list_clear(&Socket->ConnectionRequests, RejectConnectionRequest, NULL);

    // Go through accept requests and reject them
    //list_clear(&Socket->AcceptRequests, RejectAcceptRequest, NULL);
    
    if (Domain->Record) {
        DestroyAddressRecord(Domain->Record);
    }
    free(Domain);
}

oserr_t
DomainLocalCreate(
    _Out_ SocketDomain_t** DomainOut)
{
    SocketDomain_t* Domain = malloc(sizeof(SocketDomain_t));
    if (!Domain) {
        return OS_EOOM;
    }
    TRACE("DomainLocalCreate()");
    
    // Setup operations
    Domain->Ops.AddressAllocate = DomainLocalAllocateAddress;
    Domain->Ops.AddressFree     = DomainLocalFreeAddress;
    Domain->Ops.Bind            = DomainLocalBind;
    Domain->Ops.Connect         = DomainLocalConnect;
    Domain->Ops.Disconnect      = DomainLocalDisconnect;
    Domain->Ops.Accept          = DomainLocalAccept;
    Domain->Ops.Send            = DomainLocalSend;
    Domain->Ops.Receive         = DomainLocalReceive;
    Domain->Ops.Pair            = DomainLocalPair;
    Domain->Ops.GetAddress      = DomainLocalGetAddress;
    Domain->Ops.Destroy         = DomainLocalDestroy;
    Domain->Ops.Events          = NULL;
    Domain->Ops.GetOption       = NULL;
    Domain->Ops.SetOption       = NULL;
    
    Domain->ConnectedSocket = UUID_INVALID;
    Domain->Record          = NULL;
    
    *DomainOut = Domain;
    return OS_EOK;
}
