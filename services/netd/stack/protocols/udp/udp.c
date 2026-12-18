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
 * UDP socket operations and module setup. The send and receive paths are in send.c and receive.c.
 */

#include "udp-private.h"
#include <ddk/utils.h>
#include <stdlib.h>
#include <string.h>

void
NetUdpReleasePacket(
    _In_    NetUdp_t*       udp,
    _InOut_ NetPacketRef_t* packet,
    _In_    const char*     what)
{
    NetPacketDiscard(udp->Services.Packets, packet, "NET-UDP", what);
}

// Resolves a reference to an open socket. Stale references and closing sockets
// resolve to NULL.
NetUdpSocket_t*
NetUdpResolveSocket(
    _In_ NetUdp_t*                udp,
    _In_ const NetUdpSocketRef_t* ref)
{
    NetUdpSocket_t* socket = NetSlotTableResolve(&udp->Slots, ref->Slot, ref->Generation);

    if (socket == NULL || socket->State != NET_UDP_SOCKET_OPEN) {
        return NULL;
    }
    return socket;
}

// Releases a socket slot back to the slot table so existing references become
// stale. NetUdpSocketOpen reinitializes every field on reuse.
void
NetUdpFreeSocket(
    _In_ NetUdp_t* udp,
    _In_ uint32_t  slot)
{
    NetSlotTableRelease(&udp->Slots, slot);
}

// Validates that address is a specified IPv4 address. Returns OS_EINVALPARAMS
// for malformed or unspecified addresses and OS_EAFNOSUPPORT for other
// families.
oserr_t
NetUdpCheckIpv4Address(
    _In_ const NetAddress_t* address)
{
    if (!NetAddressIsValid(address)) {
        return OS_EINVALPARAMS;
    }
    if (address->Family != NET_FAMILY_IPV4) {
        return OS_EAFNOSUPPORT;
    }
    if (NetAddressIsUnspecified(address)) {
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

// Adds a BOUND port-table entry for a socket. The port table checks conflicts
// and assigns an ephemeral port when port is 0.
oserr_t
NetUdpBindSocket(
    _In_ NetUdp_t*           udp,
    _In_ uint32_t            slot,
    _In_ const NetAddress_t* local,
    _In_ uint16_t            port)
{
    NetPortTuple_t tuple;
    NetPortEntry_t entry;
    oserr_t        oserr;

    memset(&tuple, 0, sizeof(tuple));
    tuple.LocalAddress = *local;
    tuple.LocalPort = port;
    oserr = NetPortTableAdd(udp->Ports, NET_PORT_BOUND, &tuple, slot, &entry);
    if (oserr != OS_EOK) {
        return oserr;
    }
    udp->Sockets[slot].Port = entry.Self;
    return OS_EOK;
}

// Reads the port-table entry of a bound socket.
oserr_t
NetUdpGetPortEntry(
    _In_  NetUdp_t*             udp,
    _In_  const NetUdpSocket_t* socket,
    _Out_ NetPortEntry_t*       entryOut)
{
    oserr_t oserr;

    oserr = NetPortTableGet(udp->Ports, &socket->Port, entryOut);
    if (oserr != OS_EOK) {
        // A socket removes its entry only when it closes, so the entry of an
        // open socket must exist.
        ERROR("NET-UDP: the port entry of an open socket is gone: %u", oserr);
    }
    return oserr;
}

/**
 * Sockets.
 */

// Converts a socket's broadcast setting to the output-engine enum.
enum NetOutputBroadcast
NetUdpGetBroadcastPermission(
    _In_ const NetUdpSocket_t* socket)
{
    return socket->Broadcast == NET_UDP_BROADCAST_ALLOWED ? NET_OUTPUT_BROADCAST_ALLOWED : NET_OUTPUT_BROADCAST_DENIED;
}

oserr_t
NetUdpSocketOpen(
    _In_  NetUdp_t*               udp,
    _In_  const NetUdpHandlers_t* handlers,
    _Out_ NetUdpSocketRef_t*      refOut)
{
    NetUdpSocket_t* socket;
    uint32_t        slot;
    uint64_t        generation;
    oserr_t         oserr;

    if (udp == NULL || handlers == NULL || refOut == NULL || handlers->Receive == NULL ||
        handlers->SendCompleted == NULL) {
        return OS_EINVALPARAMS;
    }
    if (udp->State != NET_UDP_STATE_RUNNING) {
        return OS_ENOTCONNECTED;
    }

    oserr = NetSlotTableTake(&udp->Slots, &slot, &generation);
    if (oserr != OS_EOK) {
        // OS_EBUSY: MaxSockets sockets exist.
        return oserr;
    }

    socket = &udp->Sockets[slot];
    memset(socket, 0, sizeof(NetUdpSocket_t));
    socket->State = NET_UDP_SOCKET_OPEN;
    socket->Handlers = *handlers;
    refOut->Slot = slot;
    refOut->Generation = generation;
    return OS_EOK;
}

oserr_t
NetUdpSocketBind(
    _In_ NetUdp_t*                udp,
    _In_ const NetUdpSocketRef_t* ref,
    _In_ const NetAddress_t*      local,
    _In_ uint16_t                 port)
{
    NetAddressEntry_t assigned;
    NetUdpSocket_t*   socket;
    oserr_t           oserr;

    if (udp == NULL || ref == NULL || local == NULL) {
        return OS_EINVALPARAMS;
    }
    if (udp->State != NET_UDP_STATE_RUNNING) {
        return OS_ENOTCONNECTED;
    }

    socket = NetUdpResolveSocket(udp, ref);
    if (socket == NULL) {
        return OS_ENOENT;
    }
    if (NetPortRefIsValid(&socket->Port)) {
        // POSIX bind returns EINVAL for a socket that is already bound.
        return OS_EINVALPARAMS;
    }

    // The wildcard is allowed. Any other address must be assigned to this host.
    if (!NetAddressIsValid(local)) {
        return OS_EINVALPARAMS;
    }
    if (local->Family != NET_FAMILY_IPV4) {
        return OS_EAFNOSUPPORT;
    }
    if (!NetAddressIsUnspecified(local)) {
        oserr = NetAddressTableFindLocal(udp->Services.Addresses, local, &assigned);
        if (oserr == OS_ENOENT) {
            // The address is not assigned to an interface of this host.
            return OS_EADDRNOTAVAIL;
        }
        if (oserr != OS_EOK) {
            return oserr;
        }
    }
    return NetUdpBindSocket(udp, ref->Slot, local, port);
}

oserr_t
NetUdpSocketConnect(
    _In_ NetUdp_t*                udp,
    _In_ const NetUdpSocketRef_t* ref,
    _In_ const NetAddress_t*      remote,
    _In_ uint16_t                 port,
    _In_ uint64_t                 now)
{
    NetOutputChoice_t choice;
    NetOutputTarget_t target;
    NetPortTuple_t    tuple;
    NetPortEntry_t    entry;
    NetUdpSocket_t*   socket;
    oserr_t           oserr;

    if (udp == NULL || ref == NULL || remote == NULL || port == 0) {
        return OS_EINVALPARAMS;
    }
    oserr = NetUdpCheckIpv4Address(remote);
    if (oserr != OS_EOK) {
        return oserr;
    }
    if (udp->State != NET_UDP_STATE_RUNNING) {
        return OS_ENOTCONNECTED;
    }

    socket = NetUdpResolveSocket(udp, ref);
    if (socket == NULL) {
        return OS_ENOENT;
    }

    // A socket bound to a specific local address keeps it as the required
    // source. Route selection rejects a broadcast peer unless broadcast is
    // enabled on the socket.
    memset(&target, 0, sizeof(target));
    target.Destination = *remote;
    target.Broadcast = NetUdpGetBroadcastPermission(socket);
    if (NetPortRefIsValid(&socket->Port)) {
        oserr = NetUdpGetPortEntry(udp, socket, &entry);
        if (oserr != OS_EOK) {
            return oserr;
        }
        target.HasSource = !NetAddressIsUnspecified(&entry.Tuple.LocalAddress);
        target.Source = entry.Tuple.LocalAddress;
    }

    oserr = NetOutputQueryChoice(udp->Services.Output, &target, now, &choice);
    if (oserr != OS_EOK) {
        // For example OS_ENETUNREACH without a route to the peer, or
        // OS_EPERMISSIONS for a broadcast peer without SO_BROADCAST.
        return oserr;
    }

    // A bound socket narrows its entry to the chosen source. An unbound socket
    // gets a CONNECTED entry with an ephemeral port.
    if (NetPortRefIsValid(&socket->Port)) {
        return NetPortTableConnect(udp->Ports, &socket->Port, &choice.Source, remote, port);
    }

    memset(&tuple, 0, sizeof(tuple));
    tuple.LocalAddress = choice.Source;
    tuple.RemoteAddress = *remote;
    tuple.RemotePort = port;
    oserr = NetPortTableAdd(udp->Ports, NET_PORT_CONNECTED, &tuple, ref->Slot, &entry);
    if (oserr != OS_EOK) {
        return oserr;
    }
    socket->Port = entry.Self;
    return OS_EOK;
}

oserr_t
NetUdpSocketSetBroadcast(
    _In_ NetUdp_t*                udp,
    _In_ const NetUdpSocketRef_t* ref,
    _In_ enum NetUdpBroadcast     broadcast)
{
    NetUdpSocket_t* socket;

    if (udp == NULL || ref == NULL ||
        (broadcast != NET_UDP_BROADCAST_DENIED && broadcast != NET_UDP_BROADCAST_ALLOWED)) {
        return OS_EINVALPARAMS;
    }
    socket = NetUdpResolveSocket(udp, ref);
    if (socket == NULL) {
        return OS_ENOENT;
    }
    socket->Broadcast = broadcast;
    return OS_EOK;
}

oserr_t
NetUdpSocketClose(
    _In_ NetUdp_t*                udp,
    _In_ const NetUdpSocketRef_t* ref)
{
    NetUdpSocket_t* socket;
    oserr_t         oserr;

    if (udp == NULL || ref == NULL) {
        return OS_EINVALPARAMS;
    }

    socket = NetUdpResolveSocket(udp, ref);
    if (socket == NULL) {
        return OS_ENOENT;
    }

    // Free the port immediately so no further datagrams reach this socket.
    if (NetPortRefIsValid(&socket->Port)) {
        oserr = NetPortTableRemove(udp->Ports, &socket->Port);
        if (oserr != OS_EOK) {
            ERROR("NET-UDP: removing the port entry of a closed socket failed: %u", oserr);
        }
    }

    if (socket->SendsInFlight == 0) {
        NetUdpFreeSocket(udp, ref->Slot);
        return OS_EOK;
    }
    // Wait for the output engine to invoke __OnSendCompleted for every
    // in-flight datagram. The final completion frees the socket record.
    socket->State = NET_UDP_SOCKET_CLOSING;
    return OS_EOK;
}

oserr_t
NetUdpSocketGetTuple(
    _In_  NetUdp_t*                udp,
    _In_  const NetUdpSocketRef_t* ref,
    _Out_ NetPortTuple_t*          tupleOut)
{
    NetPortEntry_t  entry;
    NetUdpSocket_t* socket;
    oserr_t         oserr;

    if (udp == NULL || ref == NULL || tupleOut == NULL) {
        return OS_EINVALPARAMS;
    }

    socket = NetUdpResolveSocket(udp, ref);
    if (socket == NULL) {
        return OS_ENOENT;
    }
    if (!NetPortRefIsValid(&socket->Port)) {
        memset(tupleOut, 0, sizeof(NetPortTuple_t));
        return OS_EOK;
    }

    oserr = NetUdpGetPortEntry(udp, socket, &entry);
    if (oserr != OS_EOK) {
        return oserr;
    }
    *tupleOut = entry.Tuple;
    return OS_EOK;
}

/**
 * The module.
 */

// Rejects new sockets and datagrams from now on. Datagrams already queued in
// the output engine are finished when the engine quiesces, and completion
// callbacks still run for open sockets. See NetModule_t.Quiesce.
static void
__Quiesce(
    _In_ void* context)
{
    NetUdp_t* udp = context;
    udp->State = NET_UDP_STATE_QUIESCED;
}

// Returns true once the output engine has completed every in-flight datagram.
// Until then the engine can still invoke __OnSendCompleted on this module.
// See NetModule_t.IsIdle.
static bool
__IsIdle(
    _In_ void* context)
{
    NetUdp_t* udp = context;
    return udp->SendsInFlight == 0;
}

static void
__Destroy(
    _In_ void* context)
{
    NetUdp_t* udp = context;

    NetPortTableDestroy(udp->Ports);
    NetSlotTableDestroy(&udp->Slots);
    free(udp->Sends);
    free(udp);
}

// Allocates the tables of a module. On failure the caller frees the module
// with __Destroy, which tolerates partially allocated tables.
static oserr_t
__CreateTables(
    _In_ NetUdp_t*             udp,
    _In_ const NetUdpConfig_t* config)
{
    NetPortConfig_t ports = {
        .Name = "udp",
        .Capacity = config->MaxSockets,
        .EphemeralFirst = config->EphemeralFirst,
        .EphemeralLast = config->EphemeralLast,
        .Random = udp->Services.Random,
        .RandomContext = udp->Services.CoreContext
    };
    uint32_t i;
    oserr_t  oserr;

    // The port table validates capacity, ephemeral range, and random source.
    oserr = NetPortTableCreate(&ports, &udp->Ports);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // The slot table logs allocation failures itself.
    oserr = NetSlotTableInit(&udp->Slots, "udp socket", config->MaxSockets, sizeof(NetUdpSocket_t));
    if (oserr != OS_EOK) {
        return oserr;
    }
    udp->Sockets = udp->Slots.Records;

    udp->Sends = calloc(config->MaxSends, sizeof(NetUdpSend_t));
    if (udp->Sends == NULL) {
        ERROR("NET-UDP: failed to allocate %u send records", config->MaxSends);
        return OS_EOOM;
    }
    NET_SLOT_FREE_LIST_INIT(&udp->FreeSends, "udp send", udp->Sends, NextFree);
    for (i = config->MaxSends; i > 0; i--) {
        NetSlotFreeListPut(&udp->FreeSends, i - 1);
    }
    return OS_EOK;
}

oserr_t
NetUdpAdd(
    _In_  const NetModuleServices_t* services,
    _In_  NetIpv4_t*                 ipv4,
    _In_  NetIcmp_t*                 icmp,
    _In_  const NetUdpConfig_t*      config,
    _Out_ NetUdp_t**                 udpOut)
{
    NetModule_t module;
    NetUdp_t*   udp;
    oserr_t     oserr;

    if (services == NULL || ipv4 == NULL || icmp == NULL || config == NULL || udpOut == NULL ||
        config->MaxSends == 0 || config->HopLimit == 0) {
        return OS_EINVALPARAMS;
    }

    udp = calloc(1, sizeof(NetUdp_t));
    if (udp == NULL) {
        ERROR("NET-UDP: failed to allocate the UDP module");
        return OS_EOOM;
    }
    udp->Services = *services;
    udp->Config = *config;
    udp->Icmp = icmp;

    oserr = __CreateTables(udp, config);
    if (oserr != OS_EOK) {
        __Destroy(udp);
        return oserr;
    }

    // The module receives through IPv4, so it lists no EtherType.
    memset(&module, 0, sizeof(module));
    module.Name = "udp";
    module.Context = udp;
    module.Quiesce = __Quiesce;
    module.IsIdle = __IsIdle;
    module.Destroy = __Destroy;
    oserr = services->AddModule(services->CoreContext, &module, NULL);
    if (oserr != OS_EOK) {
        // A refused module was not touched by the stack, so it is freed here.
        ERROR("NET-UDP: adding the UDP module to the stack failed: %u", oserr);
        __Destroy(udp);
        return oserr;
    }

    // From here on the stack frees the module. A failure below is reported,
    // and the module stays with the stack.
    oserr = NetIpv4Register(ipv4, NET_IP_PROTOCOL_UDP, NetUdpReceive, udp);
    if (oserr != OS_EOK) {
        ERROR("NET-UDP: registering the UDP handler with IPv4 failed: %u", oserr);
        return oserr;
    }
    *udpOut = udp;
    return OS_EOK;
}

void
NetUdpGetStats(
    _In_  NetUdp_t*      udp,
    _Out_ NetUdpStats_t* statsOut)
{
    *statsOut = udp->Stats;
    statsOut->Sockets = udp->Slots.UsedCount;
    statsOut->SendsInFlight = udp->SendsInFlight;
}
