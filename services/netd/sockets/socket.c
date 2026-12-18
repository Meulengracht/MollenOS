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
 * Network Manager (Socket interface)
 * - Contains the implementation of the socket infrastructure in the network
 *   manager. There a lot of different types of sockets, like internet, ipc
 *   and bluetooth to name the popular ones.
 */
//#define __TRACE

#include <os/handle.h>
#include <ddk/utils.h>
#include <os/shm.h>
#include <internal/_shm_transfer.h>
#include <internal/_socket.h>
#include <stdlib.h>
#include <string.h>

#include "sys_socket_service_server.h"

#include "domains/domains.h"
#include "socket.h"

// Each pipe has one side in netd and one side in the clients. netd reads a
// send pipe and writes a receive pipe from one thread only: the socket monitor
// for a local socket, and the stack worker for an Internet socket. The clients
// can have many threads and processes on their side. So only the client side
// is marked as multiple, and netd never waits for another reader of a send
// pipe or another writer of a receive pipe before it commits.
// Returns the capacity the ring was given.
static size_t
InitializeStreambuffer(
    _In_ streambuffer_t* Stream,
    _In_ size_t          HeaderSize,
    _In_ bool            Send)
{
    size_t       ActualBufferSize = SOCKET_DEFAULT_BUFFER_SIZE - HeaderSize - sizeof(streambuffer_t);
    unsigned int BufferOptions    = STREAMBUFFER_GLOBAL;

    BufferOptions |= Send ? STREAMBUFFER_MULTIPLE_WRITERS : STREAMBUFFER_MULTIPLE_READERS;
    streambuffer_construct(Stream, ActualBufferSize, BufferOptions);
    return ActualBufferSize;
}

static oserr_t
CreateSocketPipe(
    _In_ SocketPipe_t* Pipe,
    _In_ bool          Send)
{
    struct OSSocketSendState* state;
    size_t                   headerSize = 0;
    oserr_t                  oserr;
    TRACE("CreateSocketPipe()");

    oserr = SHMCreate(
            &(SHM_t) {
                .Size = SOCKET_SYSMAX_BUFFER_SIZE,
                .Flags = SHM_COMMIT | SHM_CLEAN,
                .Access = SHM_ACCESS_READ | SHM_ACCESS_WRITE
            },
            &Pipe->SHM
    );
    if (oserr != OS_EOK) {
        return oserr;
    }
    
    Pipe->Stream = SHMBuffer(&Pipe->SHM);
    if (Send) {
        state = SHMBuffer(&Pipe->SHM);
        atomic_init(&state->Peer, UUID_INVALID);
        headerSize = sizeof(*state);
        Pipe->Stream = __SocketSendStream(state);
    }
    Pipe->Capacity = InitializeStreambuffer(Pipe->Stream, headerSize, Send);
    
    oserr = __SHMTransferCreate(
        Pipe->SHM.ID,
        0,
        SOCKET_SYSMAX_BUFFER_SIZE,
        GrantTokenScopeRead | GrantTokenScopeWrite,
        &Pipe->Transfer
    );
    if (oserr != OS_EOK) {
        OSHandleDestroy(&Pipe->SHM);
    }
    return oserr;
}

static void
__SocketPipeDestroy(
    _In_ SocketPipe_t* socketPipe)
{
    OSGrantTokenRevoke(socketPipe->Transfer.Token.ControlHandleID);
    OSHandleDestroy(&socketPipe->SHM);
}

static void
SetDefaultConfiguration(
    _In_ SocketConfiguration_t* Configuration)
{
    // Only set non-zero members
    Configuration->Blocking = 1;
}

oserr_t
SocketCreateImpl(
    _In_  OSHandle_t* Registration,
    _In_  int        Domain,
    _In_  int        Type,
    _In_  int        Protocol,
    _Out_ Socket_t** SocketOut)
{
    Socket_t*  socket;
    oserr_t    oserr;
    OSHandle_t osHandle;
    TRACE("[net_manager] [socket_create_impl] %i, %i, %i", 
        Domain, Type, Protocol);

    if (Type < SOCK_STREAM || Type > SOCK_SEQPACKET) {
        return OS_EINVALPARAMS;
    }

    socket = malloc(sizeof(Socket_t));
    if (!socket) {
        return OS_EOOM;
    }
    
    memset(socket, 0, sizeof(Socket_t));
    socket->PendingPackets      = 0;
    socket->DomainType          = Domain;
    socket->Type                = Type;
    socket->Protocol            = Protocol;
    SetDefaultConfiguration(&socket->Configuration);
    
    if (mtx_init(&socket->SyncObject, mtx_plain) != thrd_success) {
        free(socket);
        return OS_EOOM;
    }
    queue_construct(&socket->ConnectionRequests);
    queue_construct(&socket->AcceptRequests);

    oserr = OSHandleCreate(Registration, OS_SOCKET_ACCESS, &osHandle);
    if (oserr != OS_EOK) {
        ERROR("Failed to create socket handle");
        mtx_destroy(&socket->SyncObject);
        free(socket);
        return oserr;
    }
    
    socket->References.Initial = osHandle;
    // Event operations use the stable service resource ID. This selector is
    // not registered in the local handle table and adds no client reference.
    socket->Handle.ID = osHandle.ID;
    RB_LEAF_INIT(&socket->Header, osHandle.ID, socket);

    oserr = DomainCreate(Domain, &socket->Domain);
    if (oserr != OS_EOK) {
        ERROR("Failed to initialize the socket domain");
        OSHandleDestroy(&osHandle);
        mtx_destroy(&socket->SyncObject);
        free(socket);
        return oserr;
    }

    oserr = CreateSocketPipe(&socket->Receive, false);
    if (oserr != OS_EOK) {
        ERROR("Failed to initialize the socket receive pipe");
        DomainDestroy(socket->Domain);
        OSHandleDestroy(&osHandle);
        mtx_destroy(&socket->SyncObject);
        free(socket);
        return oserr;
    }

    oserr = CreateSocketPipe(&socket->Send, true);
    if (oserr != OS_EOK) {
        ERROR("Failed to initialize the socket send pipe");
        DomainDestroy(socket->Domain);
        __SocketPipeDestroy(&socket->Receive);
        OSHandleDestroy(&osHandle);
        mtx_destroy(&socket->SyncObject);
        free(socket);
        return oserr;
    }
    
    *SocketOut = socket;
    return OS_EOK;
}

oserr_t
SocketShutdownImpl(
    _In_ Socket_t* Socket,
    _In_ int       Options)
{
    // These are protocol operations, not flags (READ is zero).
    switch (Options) {
        case SYS_CLOSE_OPTIONS_READ:
        case SYS_CLOSE_OPTIONS_WRITE:
        case SYS_CLOSE_OPTIONS_READ_WRITE:
            // Do not change shared pipes until the domain can finish all sends,
            // propagate peer EOF and wake blocked IO.
            return OS_ENOTSUPPORTED;
        case SYS_CLOSE_OPTIONS_DESTROY:
            break;
        default:
            return OS_EINVALPARAMS;
    }

    if (SocketDisconnectImpl(Socket) == OS_EINPROGRESS) {
        return OS_EINPROGRESS;
    }
    SocketDestroyImpl(Socket);
    return OS_EOK;
}

oserr_t
SocketDisconnectImpl(
    _In_ Socket_t* Socket)
{
    oserr_t status;

    mtx_lock(&Socket->SyncObject);
    // A final close also cancels pending accept/connect requests on a passive
    // socket. Disconnection therefore runs even when no peer is connected.
    // OS_ENOTCONNECTED from a local socket without a peer is normal.
    status = DomainDisconnect(Socket);
    mtx_unlock(&Socket->SyncObject);
    if (status == OS_EINPROGRESS) {
        return OS_EINPROGRESS;
    }
    if (status != OS_EOK && status != OS_ENOTCONNECTED) {
        WARNING("[socket] disconnecting socket %u failed: %u", Socket->Handle.ID, status);
    }
    return OS_EOK;
}

void
SocketDestroyImpl(
    _In_ Socket_t* Socket)
{
    mtx_destroy(&Socket->SyncObject);
    free(Socket->QueuedPacket.Data);
    
    DomainDestroy(Socket->Domain);
    __SocketPipeDestroy(&Socket->Receive);
    __SocketPipeDestroy(&Socket->Send);
    if (Socket->References.ExportControl != UUID_INVALID) {
        OSGrantTokenRevoke(Socket->References.ExportControl);
    }
    OSHandleDestroy(&Socket->References.Initial);
    free(Socket);
}

oserr_t
SocketListenImpl(
    _In_ Socket_t* Socket,
    _In_ int       ConnectionCount)
{
    if (ConnectionCount < 0) {
        return OS_EINVALPARAMS;
    }
    
    Socket->Configuration.Passive = 1;
    Socket->Configuration.Backlog = ConnectionCount;
    return OS_EOK;
}

oserr_t
SetSocketOptionImpl(
    _In_ Socket_t*        Socket,
    _In_ int              Protocol,
    _In_ unsigned int     Option,
    _In_ const void*      Data,
    _In_ socklen_t        DataLength)
{
    return DomainSetOption(Socket, Protocol, Option, Data, DataLength);
}
    
oserr_t
GetSocketOptionImpl(
    _In_ Socket_t*         Socket,
    _In_  int              Protocol,
    _In_  unsigned int     Option,
    _In_  void*            Data,
    _Out_ socklen_t*       DataLengthOut)
{
    return DomainGetOption(Socket, Protocol, Option, Data, DataLengthOut);
}

streambuffer_t*
GetSocketSendStream(
    _In_ Socket_t* Socket)
{
    return (streambuffer_t*)Socket->Send.Stream;
}

streambuffer_t*
GetSocketRecvStream(
    _In_ Socket_t* Socket)
{
    return (streambuffer_t*)Socket->Receive.Stream;
}

oserr_t
SocketSetQueuedPacket(
    _In_ Socket_t*   Socket,
    _In_ const void* Payload,
    _In_ size_t      Length)
{
    Socket->QueuedPacket.Length = Length;
    Socket->QueuedPacket.Data   = (void*)Payload;
    return OS_EOK;
}

size_t
SocketGetQueuedPacket(
    _In_ Socket_t* Socket,
    _In_ void**    Buffer)
{
    size_t Length = Socket->QueuedPacket.Length;
    if (Length) {
        *Buffer = (void*)Socket->QueuedPacket.Data;
        Socket->QueuedPacket.Data   = NULL;
        Socket->QueuedPacket.Length = 0;
    }
    return Length;
}
