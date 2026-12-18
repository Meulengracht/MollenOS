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

#ifndef __NETMANAGER_DOMAINS_H__
#define __NETMANAGER_DOMAINS_H__

#include <os/osdefs.h>
#include <os/types/net.h>
#include <gracht/link/vali.h>
#include <threads.h>

struct sockaddr;
struct NetInet;
typedef struct Socket Socket_t;
typedef struct SocketDomain SocketDomain_t;

typedef oserr_t (*DomainAllocateAddressFn)(Socket_t*);
typedef void    (*DomainFreeAddressFn)(Socket_t*);
typedef oserr_t (*DomainBindFn)(struct gracht_message*, Socket_t*, const struct sockaddr*);
typedef oserr_t (*DomainConnectFn)(struct gracht_message*, Socket_t*, const struct sockaddr*);
typedef oserr_t (*DomainDisconnectFn)(Socket_t*);
typedef oserr_t (*DomainAcceptFn)(struct gracht_message*, Socket_t*);
typedef oserr_t (*DomainSendFn)(Socket_t*);
typedef oserr_t (*DomainReceiveFn)(Socket_t*);
typedef oserr_t (*DomainPairFn)(Socket_t*, Socket_t*);
typedef oserr_t (*DomainGetAddressFn)(Socket_t*, int, struct sockaddr*);
typedef void    (*DomainDestroyFn)(SocketDomain_t*);
typedef oserr_t (*DomainEventsFn)(Socket_t*, unsigned int);
typedef oserr_t (*DomainGetOptionFn)(Socket_t*, int, unsigned int, void*, socklen_t*);
typedef oserr_t (*DomainSetOptionFn)(Socket_t*, int, unsigned int, const void*, socklen_t);

typedef struct SocketDomainOps {
    DomainAllocateAddressFn  AddressAllocate;
    DomainFreeAddressFn      AddressFree;
    DomainBindFn             Bind;
    DomainConnectFn          Connect;
    DomainDisconnectFn       Disconnect;
    DomainAcceptFn           Accept;
    DomainSendFn             Send;
    DomainReceiveFn          Receive;
    DomainPairFn             Pair;
    DomainGetAddressFn       GetAddress;
    DomainDestroyFn          Destroy;
    // Optional. A domain with Events gets the I/O set events of its sockets
    // itself, and the socket monitor leaves its own send queue out.
    DomainEventsFn           Events;
    // Optional. Without them every option is unsupported.
    DomainGetOptionFn        GetOption;
    DomainSetOptionFn        SetOption;
} SocketDomainOps_t;

oserr_t
DomainCreate(
    _In_ int              DomainType,
    _In_ SocketDomain_t** DomainOut);

void
DomainDestroy(
    _In_ SocketDomain_t* Domain);

oserr_t
DomainAllocateAddress(
    _In_ Socket_t* Socket);

/**
 * @brief Binds a socket to an address. On success the domain sends the reply
 * to message, now or when the bind has ended. On failure the caller replies.
 */
oserr_t
DomainUpdateAddress(
    _In_ struct gracht_message* message,
    _In_ Socket_t*              socket,
    _In_ const struct sockaddr* address);

void
DomainFreeAddress(
    _In_ Socket_t* Socket);

oserr_t
DomainConnect(
    _In_ struct gracht_message* message,
    _In_ Socket_t*              socket,
    _In_ const struct sockaddr* address);

oserr_t
DomainDisconnect(
    _In_ Socket_t* Socket);

oserr_t
DomainAccept(
    _In_ struct gracht_message* message,
    _In_ Socket_t*              socket);

oserr_t
DomainPair(
    _In_ Socket_t* Socket1,
    _In_ Socket_t* Socket2);

oserr_t
DomainSend(
    _In_ Socket_t* Socket);

oserr_t
DomainReceive(
    _In_ Socket_t* Socket);

oserr_t
DomainGetAddress(
    _In_ Socket_t*        Socket,
    _In_ int              Source,
    _In_ struct sockaddr* Address);

/**
 * @brief Tells if the domain of a socket handles the I/O set events of the
 * socket itself (see DomainEvents).
 */
bool
DomainHandlesEvents(
    _In_ Socket_t* socket);

/**
 * @brief Hands I/O set events of a socket to its domain. Runs on the socket
 * monitor with the manager execution lock held. The socket may be freed
 * before this returns, so the caller must not use it afterwards.
 *
 * @return OS_EOK, or the error of the domain, which the caller logs.
 */
oserr_t
DomainEvents(
    _In_ Socket_t*    socket,
    _In_ unsigned int events);

/**
 * @brief Reads a socket option through the domain of the socket.
 *
 * @return OS_EOK with the value in data and its length in lengthOut, or
 *         OS_ENOTSUPPORTED for a domain or an option without support.
 */
oserr_t
DomainGetOption(
    _In_  Socket_t*    socket,
    _In_  int          protocol,
    _In_  unsigned int option,
    _In_  void*        data,
    _Out_ socklen_t*   lengthOut);

/**
 * @brief Sets a socket option through the domain of the socket.
 *
 * @return OS_EOK, the error of the domain for a value it refuses, or
 *         OS_ENOTSUPPORTED for a domain or an option without support.
 */
oserr_t
DomainSetOption(
    _In_ Socket_t*    socket,
    _In_ int          protocol,
    _In_ unsigned int option,
    _In_ const void*  data,
    _In_ socklen_t    length);

/**
 * @brief Gives the Internet domain the Internet socket layer of the packet
 * stack and sets the hooks of the layer. Until then, and in builds without
 * the stack, creating an AF_INET socket fails with OS_ENOTSUPPORTED. Call it
 * with the manager execution lock held, before the first AF_INET socket.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a NULL layer, OS_EEXISTS if a layer is
 *         set already, or the error of NetInetSetHooks.
 */
oserr_t
DomainInternetSetLayer(
    _In_ struct NetInet* inet);

#endif //!__NETMANAGER_DOMAINS_H__
