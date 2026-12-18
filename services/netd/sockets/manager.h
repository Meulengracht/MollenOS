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
 * Network Manager
 * - Contains the implementation of the infrastructure in the network
 *   manager. There a lot of different types of sockets, like internet, ipc
 *   and bluetooth to name the popular ones.
 */

#ifndef __NET_MANAGER_H__
#define __NET_MANAGER_H__

#include <os/osdefs.h>
#include <gracht/link/vali.h>
#include <inet/socket.h>

struct sys_shm_transfer;
struct NetInet;
struct sys_grant_token;
struct sys_socket_info;
typedef struct Socket Socket_t;
typedef struct SocketDescriptor SocketDescriptor_t;

#define NETWORK_MANAGER_MONITOR_MAX_EVENTS 32
#define NETWORK_MANAGER_SEND_BUDGET 16

// Called by domains under the manager execution lock after a full receive pipe.
void NetworkManagerSocketWaitForCredit(Socket_t* sender, Socket_t* receiver);

oserr_t
NetworkManagerInitialize(void);

/**
 * @brief Connects the Internet sockets to the Internet socket layer of the
 * packet stack (stack/inet/inet.h). Call it once, after the runtime of the
 * stack has started and before AF_INET sockets are created. Without it, they
 * are refused with OS_ENOTSUPPORTED.
 *
 * @return OS_EOK, or the error of DomainInternetSetLayer.
 */
oserr_t
NetworkManagerSetInet(
    _In_ struct NetInet* inet);

oserr_t
NetworkManagerSocketCreate(
    _In_  int                      Domain,
    _In_  int                      Type,
    _In_  int                      Protocol,
    _Out_ uuid_t*                  HandleOut,
    _Out_ struct sys_shm_transfer* RecvBufferOut,
    _Out_ struct sys_shm_transfer* SendBufferOut);

/**
 * @brief Exports a newly created socket to the authenticated request's group.
 * The initial reference is released after the single-use reply token is ready.
 * Deferred accept messages carry the original authenticated security context.
 * @param message Request selecting the recipient.
 * @param resource Service resource ID returned by creation.
 * @param referenceOut Receives the initial client token.
 * @param infoOut Receives the existing ring transfers and socket type.
 * @return OS_EOK, or an authentication, token or resource error.
 */
oserr_t
NetworkManagerSocketExport(
    _In_  const struct gracht_message* message,
    _In_  uuid_t                       resource,
    _Out_ struct sys_grant_token*      referenceOut,
    _Out_ struct sys_socket_info*      infoOut);

oserr_t
NetworkManagerSocketShutdown(
    _In_ uuid_t Handle,
    _In_ int    Options);

/**
 * @brief Binds a socket. On success the domain replies to message, now or
 * when the bind has ended. On failure the caller replies.
 */
oserr_t
NetworkManagerSocketBind(
    _In_ struct gracht_message* message,
    _In_ uuid_t                 Handle,
    _In_ const struct sockaddr* Address);

oserr_t
NetworkManagerSocketConnect(
    _In_ struct gracht_message* message,
    _In_ uuid_t                 handle,
    _In_ const struct sockaddr* address);

oserr_t
NetworkManagerSocketAccept(
    _In_ struct gracht_message* message,
    _In_ uuid_t                 handle);

oserr_t
NetworkManagerSocketPair(
    _In_ uuid_t Handle1,
    _In_ uuid_t Handle2);

oserr_t
NetworkManagerSocketListen(
    _In_ uuid_t Handle,
    _In_ int    ConnectionCount);

oserr_t
NetworkManagerSocketSetOption(
    _In_ uuid_t           Handle,
    _In_ int              Protocol,
    _In_ unsigned int     Option,
    _In_ const void*      Data,
    _In_ socklen_t        DataLength);

oserr_t
NetworkManagerSocketGetOption(
    _In_  uuid_t           Handle,
    _In_  int              Protocol,
    _In_  unsigned int     Option,
    _In_  void*            Data,
    _Out_ socklen_t*       DataLengthOut);

oserr_t
NetworkManagerSocketGetAddress(
    _In_ uuid_t           Handle,
    _In_ int              Source,
    _In_ struct sockaddr* Address);

/**
 * @brief Finds a socket while the caller holds the manager execution lock.
 * The pointer, including any peer pointers, is valid only until the operation
 * ends. Deferred work must save the handle and look up the socket again.
 *
 * @param Handle The socket handle to look up.
 * @return The socket, or NULL if the handle is not registered.
 */
Socket_t*
NetworkManagerSocketGetUnsafe(
    _In_ uuid_t Handle);

#endif //!__NET_MANAGER_H__
