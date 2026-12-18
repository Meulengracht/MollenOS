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
 * Connects one pure DHCPv4 client core (ifconfig/dhcp/client.h) per interface
 * to the stack through stack/control/control.h and one shared UDP socket on
 * 0.0.0.0:68.
 */

#include "ifconfig-private.h"
#include "../stack/base/packet/packet.h"
#include <ddk/utils.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(NET_DHCP_TIME_NONE == NET_TIME_NONE, "NET_DHCP_TIME_NONE must match NET_TIME_NONE");

// The bytes of an IPv4 address for a log message.
#define __IPV4_FORMAT        "%u.%u.%u.%u"
#define __IPV4_ARGS(address) (address)->Bytes[0], (address)->Bytes[1], (address)->Bytes[2], (address)->Bytes[3]

// Finds the active slot of an interface, or NULL if no client runs for it.
static NetIfconfigDhcpSlot_t*
__FindSlot(
    _In_ const NetIfconfigDhcp_t* dhcp,
    _In_ const NetInterfaceRef_t* interfaceRef)
{
    NetIfconfigDhcpSlot_t* slot;

    if (interfaceRef->Slot >= dhcp->MaxInterfaces) {
        return NULL;
    }
    slot = &dhcp->Slots[interfaceRef->Slot];
    if (slot->Client.State == NET_DHCP_STATE_NONE || !NetInterfaceRefEquals(&slot->Interface, interfaceRef)) {
        return NULL;
    }
    return slot;
}

// Resets a slot to unused while keeping its back-pointer and slot index.
static void
__ClearSlot(
    _InOut_ NetIfconfigDhcpSlot_t* slot)
{
    NetIfconfigDhcp_t* dhcp = slot->Dhcp;
    uint32_t           index = slot->Slot;

    memset(slot, 0, sizeof(*slot));
    slot->Dhcp = dhcp;
    slot->Slot = index;
}

/**
 * Route and address helpers through the control module.
 */

// The route of a lease to its subnet, without a next hop.
static NetRoute_t
__SubnetRoute(
    _In_ const NetIfconfigDhcpSlot_t* slot,
    _In_ const NetDhcpLease_t*        lease)
{
    NetRoute_t route;
    uint32_t   bit;

    memset(&route, 0, sizeof(route));
    route.Destination = lease->Address;
    for (bit = lease->PrefixLength; bit < 32; bit++) {
        route.Destination.Bytes[bit / 8] &= (uint8_t)~(0x80U >> (bit % 8));
    }
    route.PrefixLength = lease->PrefixLength;
    route.Interface = slot->Interface;
    return route;
}

// The default route of a lease, through its router.
static NetRoute_t
__DefaultRoute(
    _In_ const NetIfconfigDhcpSlot_t* slot,
    _In_ const NetDhcpLease_t*        lease)
{
    NetRoute_t route;

    memset(&route, 0, sizeof(route));
    route.Destination.Family = NET_FAMILY_IPV4;
    route.Interface = slot->Interface;
    route.HasNextHop = true;
    route.NextHop = lease->Router;
    return route;
}

// Removes one route of a lease. A route that is gone already was removed by
// someone else, which is logged as a warning.
static void
__RemoveRoute(
    _In_ NetIfconfigDhcp_t* dhcp,
    _In_ const NetRoute_t*  route,
    _In_ const char*        what)
{
    oserr_t oserr;

    oserr = NetControlRemoveRoute(dhcp->Control, route);
    if (oserr == OS_ENOENT) {
        WARNING("NET-DHCP: the %s of a lease was removed already", what);
    } else if (oserr != OS_EOK) {
        ERROR("NET-DHCP: removing the %s of a lease failed: %u", what, oserr);
    }
}

// Removes the address entry of a lease. See __RemoveRoute.
static void
__RemoveAddress(
    _In_ NetIfconfigDhcp_t*     dhcp,
    _In_ const NetAddressRef_t* addressRef)
{
    oserr_t oserr;

    oserr = NetControlRemoveAddress(dhcp->Control, addressRef);
    if (oserr == OS_ENOENT) {
        WARNING("NET-DHCP: the address of a lease was removed already");
    } else if (oserr != OS_EOK) {
        ERROR("NET-DHCP: removing the address of a lease failed: %u", oserr);
    }
}

// Adds the address, the subnet route and the default route of a lease to the
// tables, in that order, since the routes are of no use without the address.
// A step that fails undoes the steps before it.
static oserr_t
__InstallLease(
    _InOut_ NetIfconfigDhcpSlot_t* slot,
    _In_    const NetDhcpLease_t*  lease)
{
    NetIfconfigDhcp_t*    dhcp = slot->Dhcp;
    NetInterfaceAddress_t value;
    NetAddressRef_t       addressRef;
    NetRoute_t            subnet = __SubnetRoute(slot, lease);
    NetRoute_t            router = __DefaultRoute(slot, lease);
    oserr_t               oserr;

    memset(&value, 0, sizeof(value));
    value.Address = lease->Address;
    value.PrefixLength = lease->PrefixLength;
    value.Interface = slot->Interface;
    value.State = NET_ADDRESS_PREFERRED;
    value.PreferredUntil = lease->ExpiresAt;
    value.ValidUntil = lease->ExpiresAt;
    oserr = NetControlAddAddress(dhcp->Control, &value, &addressRef);
    if (oserr != OS_EOK) {
        ERROR("NET-DHCP: adding the address " __IPV4_FORMAT "/%u failed: %u",
              __IPV4_ARGS(&lease->Address), lease->PrefixLength, oserr);
        return oserr;
    }

    oserr = NetControlAddRoute(dhcp->Control, &subnet);
    if (oserr != OS_EOK) {
        ERROR("NET-DHCP: adding the subnet route of " __IPV4_FORMAT " failed: %u",
              __IPV4_ARGS(&lease->Address), oserr);
        __RemoveAddress(dhcp, &addressRef);
        return oserr;
    }

    if (lease->Router.Family != NET_FAMILY_NONE) {
        oserr = NetControlAddRoute(dhcp->Control, &router);
        if (oserr != OS_EOK) {
            ERROR("NET-DHCP: adding the default route through " __IPV4_FORMAT " failed: %u",
                  __IPV4_ARGS(&lease->Router), oserr);
            __RemoveRoute(dhcp, &subnet, "subnet route");
            __RemoveAddress(dhcp, &addressRef);
            return oserr;
        }
    }

    slot->InstalledLease = *lease;
    slot->AddressRef = addressRef;
    slot->LeaseState = NET_IFCONFIG_LEASE_INSTALLED;
    return OS_EOK;
}

/**
 * Client core callbacks.
 */

// Defined after the receive path, whose functions it hands to UDP.
static oserr_t
__OpenSocket(
    _In_ NetIfconfigDhcp_t* dhcp);

static void
__StopTimer(
    _In_ void* context)
{
    NetIfconfigDhcpSlot_t* slot = context;
    NetIfconfigDhcp_t*     dhcp = slot->Dhcp;
    oserr_t                oserr;

    if (slot->Timer.Generation == 0) {
        return;
    }
    oserr = NetControlCancelTimer(dhcp->Control, &slot->Timer);
    if (oserr != OS_EOK) {
        // The reference is cleared when the timer fires, so it must still be
        // pending.
        ERROR("NET-DHCP: cancelling the timer of interface slot %u failed: %u", slot->Slot, oserr);
    }
    memset(&slot->Timer, 0, sizeof(NetTimerRef_t));
}

static oserr_t
__StartTimer(
    _In_ void*    context,
    _In_ uint64_t deadline)
{
    NetIfconfigDhcpSlot_t* slot = context;
    NetIfconfigDhcp_t*     dhcp = slot->Dhcp;
    oserr_t                oserr;

    __StopTimer(slot);

    oserr = NetControlStartTimer(
        dhcp->Control,
        deadline,
        slot->Slot,
        slot->Interface.Generation,
        &slot->Timer
    );
    if (oserr != OS_EOK) {
        memset(&slot->Timer, 0, sizeof(NetTimerRef_t));
        return oserr;
    }
    return OS_EOK;
}

static oserr_t
__Send(
    _In_ void*               context,
    _In_ const NetAddress_t* destination,
    _In_ uint16_t            destinationPort,
    _In_ const uint8_t*      data,
    _In_ uint32_t            length,
    _In_ uint64_t            now)
{
    NetIfconfigDhcpSlot_t* slot = context;
    NetIfconfigDhcp_t*     dhcp = slot->Dhcp;
    NetUdpSpan_t           span;
    oserr_t                oserr;

    oserr = __OpenSocket(dhcp);
    if (oserr != OS_EOK) {
        return oserr;
    }

    span = (NetUdpSpan_t) { .Data = data, .Length = length };
    oserr = NetUdpSocketSendBytesOn(
        dhcp->Udp,
        &dhcp->Socket,
        &slot->Interface,
        destination,
        destinationPort,
        &span,
        1,
        slot->Slot,
        now
    );
    if (oserr != OS_EOK) {
        // For example OS_EHOSTUNREACHABLE while the interface cannot send, or
        // OS_EBUSY while UDP has no room.
        TRACE("NET-DHCP: interface slot %u could not send: %u", slot->Slot, oserr);
    }
    return oserr;
}

static oserr_t
__ApplyLease(
    _In_ void*                   context,
    _In_ const NetDhcpLease_t*   lease,
    _In_ enum NetDhcpLeaseAction action)
{
    NetIfconfigDhcpSlot_t* slot = context;
    NetIfconfigDhcp_t*     dhcp = slot->Dhcp;
    oserr_t                oserr;

    if (action == NET_DHCP_LEASE_EXTEND) {
        oserr = NetControlSetAddressLifetimes(
            dhcp->Control,
            &slot->AddressRef,
            lease->ExpiresAt,
            lease->ExpiresAt
        );
        if (oserr != OS_EOK) {
            ERROR("NET-DHCP: extending the lifetimes of " __IPV4_FORMAT " failed: %u",
                  __IPV4_ARGS(&lease->Address), oserr);
            return oserr;
        }
        slot->InstalledLease = *lease;
        return OS_EOK;
    }
    return __InstallLease(slot, lease);
}

static void
__RemoveLease(
    _In_ void* context)
{
    NetIfconfigDhcpSlot_t* slot = context;
    NetIfconfigDhcp_t*     dhcp = slot->Dhcp;
    NetRoute_t             route;

    if (slot->LeaseState != NET_IFCONFIG_LEASE_INSTALLED) {
        return;
    }
    if (slot->InstalledLease.Router.Family != NET_FAMILY_NONE) {
        route = __DefaultRoute(slot, &slot->InstalledLease);
        __RemoveRoute(dhcp, &route, "default route");
    }
    route = __SubnetRoute(slot, &slot->InstalledLease);
    __RemoveRoute(dhcp, &route, "subnet route");
    __RemoveAddress(dhcp, &slot->AddressRef);
    slot->LeaseState = NET_IFCONFIG_LEASE_NONE;
    memset(&slot->InstalledLease, 0, sizeof(slot->InstalledLease));
    memset(&slot->AddressRef, 0, sizeof(slot->AddressRef));
}

static uint32_t
__Random(
    _In_ void* context)
{
    NetIfconfigDhcpSlot_t* slot = context;
    NetIfconfigDhcp_t*     dhcp = slot->Dhcp;

    return NetControlRandom(dhcp->Control);
}

static oserr_t
__GetLinkAddress(
    _In_  void*   context,
    _Out_ uint8_t macOut[NET_MAC_SIZE])
{
    NetIfconfigDhcpSlot_t* slot = context;
    NetIfconfigDhcp_t*     dhcp = slot->Dhcp;
    NetInterface_t         interface;
    oserr_t                oserr;

    oserr = NetControlGetInterface(dhcp->Control, &slot->Interface, &interface);
    if (oserr != OS_EOK) {
        return oserr;
    }
    memcpy(macOut, interface.Config.Mac, NET_MAC_SIZE);
    return OS_EOK;
}

/**
 * UDP socket callbacks.
 */

static void
__OnSendCompleted(
    _In_ void*    context,
    _In_ uint64_t cookie,
    _In_ oserr_t  status)
{
    NetIfconfigDhcp_t* dhcp = context;

    if (status != OS_EOK) {
        TRACE("NET-DHCP: the message of interface slot %llu failed: %u", (unsigned long long)cookie, status);
        dhcp->Stats.SendsFailed++;
    }
}

// Copies the UDP payload out into the shared buffer and releases the packet
// before the client acts.
static void
__Receive(
    _In_    void*                   context,
    _In_    uint64_t                now,
    _In_    NetPacketContext_t*     packets,
    _InOut_ NetPacketRef_t*         payload,
    _In_    const NetUdpDatagram_t* datagram)
{
    NetIfconfigDhcp_t*     dhcp = context;
    NetIfconfigDhcpSlot_t* slot;
    uint32_t               length;
    oserr_t                oserr;

    oserr = NetPacketGetLength(packets, payload, &length);
    if (oserr != OS_EOK) {
        NetPacketDiscard(packets, payload, "NET-DHCP", "a received DHCP message");
        ERROR("NET-DHCP: reading the length of a received message failed: %u", oserr);
        dhcp->Stats.Received++;
        dhcp->Stats.Dropped[NET_DHCP_DROP_INTERNAL]++;
        return;
    }
    if (length > sizeof(dhcp->ReplyBuffer)) {
        NetPacketDiscard(packets, payload, "NET-DHCP", "an oversized DHCP message");
        dhcp->Stats.Received++;
        dhcp->Stats.Dropped[NET_DHCP_DROP_TOO_LONG]++;
        return;
    }
    if (length > 0) {
        oserr = NetPacketCopyTo(packets, payload, 0, length, dhcp->ReplyBuffer, sizeof(dhcp->ReplyBuffer));
        if (oserr != OS_EOK) {
            NetPacketDiscard(packets, payload, "NET-DHCP", "a received DHCP message");
            ERROR("NET-DHCP: copying a received message failed: %u", oserr);
            dhcp->Stats.Received++;
            dhcp->Stats.Dropped[NET_DHCP_DROP_INTERNAL]++;
            return;
        }
    }
    NetPacketDiscard(packets, payload, "NET-DHCP", "a received DHCP message");

    slot = __FindSlot(dhcp, &datagram->Interface);
    if (slot == NULL) {
        NetDhcpClientDropUnmatched(&dhcp->Stats, dhcp->ReplyBuffer, length);
        return;
    }
    NetDhcpClientOnReply(&slot->Client, now, datagram->SourcePort, dhcp->ReplyBuffer, length);
}

// Opens the shared socket on 0.0.0.0:68, if it is not open. Every message is a
// broadcast or may be one, so the socket allows broadcast (SO_BROADCAST).
static oserr_t
__OpenSocket(
    _In_ NetIfconfigDhcp_t* dhcp)
{
    static const NetAddress_t any = { .Family = NET_FAMILY_IPV4 };
    NetUdpHandlers_t          handlers = {
        .Context = dhcp, .Receive = __Receive, .SendCompleted = __OnSendCompleted
    };
    NetUdpSocketRef_t         socket;
    oserr_t                   oserr;
    oserr_t                   closed;

    if (dhcp->Socket.Generation != 0) {
        return OS_EOK;
    }

    oserr = NetUdpSocketOpen(dhcp->Udp, &handlers, &socket);
    if (oserr != OS_EOK) {
        ERROR("NET-DHCP: opening the UDP socket failed: %u", oserr);
        return oserr;
    }
    oserr = NetUdpSocketSetBroadcast(dhcp->Udp, &socket, NET_UDP_BROADCAST_ALLOWED);
    if (oserr != OS_EOK) {
        ERROR("NET-DHCP: allowing broadcast on the UDP socket failed: %u", oserr);
        closed = NetUdpSocketClose(dhcp->Udp, &socket);
        if (closed != OS_EOK) {
            ERROR("NET-DHCP: closing the UDP socket without broadcast failed: %u", closed);
        }
        return oserr;
    }
    oserr = NetUdpSocketBind(dhcp->Udp, &socket, &any, NET_DHCP_CLIENT_PORT);
    if (oserr != OS_EOK) {
        // OS_EADDRINUSE if another socket has port 68.
        ERROR("NET-DHCP: binding the UDP socket to port %u failed: %u", NET_DHCP_CLIENT_PORT, oserr);
        closed = NetUdpSocketClose(dhcp->Udp, &socket);
        if (closed != OS_EOK) {
            ERROR("NET-DHCP: closing the unbound UDP socket failed: %u", closed);
        }
        return oserr;
    }
    dhcp->Socket = socket;
    return OS_EOK;
}

/**
 * Internal API used by ifconfig.c.
 */

oserr_t
NetIfconfigDhcpInit(
    _Out_ NetIfconfigDhcp_t* dhcp,
    _In_  NetControl_t*      control,
    _In_  NetUdp_t*          udp,
    _In_  uint32_t           maxInterfaces)
{
    uint32_t i;

    if (dhcp == NULL || control == NULL || udp == NULL || maxInterfaces == 0) {
        return OS_EINVALPARAMS;
    }

    memset(dhcp, 0, sizeof(*dhcp));
    dhcp->Slots = calloc(maxInterfaces, sizeof(NetIfconfigDhcpSlot_t));
    if (dhcp->Slots == NULL) {
        ERROR("NET-DHCP: failed to allocate %u interface slots", maxInterfaces);
        return OS_EOOM;
    }
    for (i = 0; i < maxInterfaces; i++) {
        dhcp->Slots[i].Dhcp = dhcp;
        dhcp->Slots[i].Slot = i;
    }
    dhcp->Control = control;
    dhcp->Udp = udp;
    dhcp->MaxInterfaces = maxInterfaces;
    return OS_EOK;
}

void
NetIfconfigDhcpDestroy(
    _InOut_ NetIfconfigDhcp_t* dhcp)
{
    if (dhcp == NULL) {
        return;
    }
    free(dhcp->Slots);
    memset(dhcp, 0, sizeof(*dhcp));
}

oserr_t
NetIfconfigDhcpStartInterface(
    _InOut_ NetIfconfigDhcp_t*    dhcp,
    _In_    const NetInterface_t* entry)
{
    NetDhcpClientCallbacks_t callbacks;
    NetIfconfigDhcpSlot_t*   slot;
    oserr_t                  oserr;

    if (entry->Self.Slot >= dhcp->MaxInterfaces) {
        ERROR("NET-DHCP: interface slot %u is beyond the %u slots of the client",
              entry->Self.Slot, dhcp->MaxInterfaces);
        return OS_EINVALPARAMS;
    }
    slot = &dhcp->Slots[entry->Self.Slot];
    if (slot->Client.State != NET_DHCP_STATE_NONE) {
        ERROR("NET-DHCP: interface slot %u still had a client", entry->Self.Slot);
        NetDhcpClientStop(&slot->Client);
    }
    __ClearSlot(slot);

    // A socket that cannot be opened now is opened at the first send.
    // __OpenSocket logged why.
    if (__OpenSocket(dhcp) != OS_EOK) {
        TRACE("NET-DHCP: device %u port %u starts without the socket", entry->Config.Device, entry->Config.Port);
    }

    callbacks.Context = slot;
    callbacks.Send = __Send;
    callbacks.StartTimer = __StartTimer;
    callbacks.StopTimer = __StopTimer;
    callbacks.ApplyLease = __ApplyLease;
    callbacks.RemoveLease = __RemoveLease;
    callbacks.Random = __Random;
    callbacks.GetLinkAddress = __GetLinkAddress;
    oserr = NetDhcpClientInit(&slot->Client, &callbacks, &dhcp->Stats);
    if (oserr != OS_EOK) {
        ERROR("NET-DHCP: initializing the client core for slot %u failed: %u", entry->Self.Slot, oserr);
        return oserr;
    }
    slot->Interface = entry->Self;
    TRACE("NET-DHCP: device %u port %u waits for its link", entry->Config.Device, entry->Config.Port);
    return OS_EOK;
}

void
NetIfconfigDhcpOnLinkUp(
    _InOut_ NetIfconfigDhcp_t*       dhcp,
    _In_    const NetInterfaceRef_t* interfaceRef,
    _In_    uint64_t                 now)
{
    NetIfconfigDhcpSlot_t* slot = __FindSlot(dhcp, interfaceRef);

    if (slot == NULL) {
        return;
    }
    NetDhcpClientOnLinkUp(&slot->Client, now);
}

void
NetIfconfigDhcpOnLinkDown(
    _InOut_ NetIfconfigDhcp_t*       dhcp,
    _In_    const NetInterfaceRef_t* interfaceRef)
{
    NetIfconfigDhcpSlot_t* slot = __FindSlot(dhcp, interfaceRef);

    if (slot == NULL) {
        return;
    }
    NetDhcpClientOnLinkDown(&slot->Client);
}

void
NetIfconfigDhcpOnRemoved(
    _InOut_ NetIfconfigDhcp_t*       dhcp,
    _In_    const NetInterfaceRef_t* interfaceRef)
{
    NetIfconfigDhcpSlot_t* slot = __FindSlot(dhcp, interfaceRef);

    if (slot == NULL) {
        return;
    }
    // The stack removed the address and the routes with the interface, so only
    // the slot and its timer are left.
    TRACE("NET-DHCP: interface slot %u was removed", slot->Slot);
    NetDhcpClientStop(&slot->Client);
    __ClearSlot(slot);
}

void
NetIfconfigDhcpOnTimer(
    _InOut_ NetIfconfigDhcp_t* dhcp,
    _In_    uint64_t           now,
    _In_    uint64_t           targetId,
    _In_    uint64_t           targetGeneration)
{
    NetIfconfigDhcpSlot_t* slot;

    if (targetId >= dhcp->MaxInterfaces) {
        return;
    }
    slot = &dhcp->Slots[targetId];
    if (slot->Client.State == NET_DHCP_STATE_NONE || slot->Interface.Generation != targetGeneration) {
        // The interface was removed while the timer waited.
        return;
    }

    // The timer queue removed the timer before it handed out the event.
    memset(&slot->Timer, 0, sizeof(NetTimerRef_t));
    NetDhcpClientOnTimer(&slot->Client, now);
}

void
NetIfconfigDhcpQuiesce(
    _InOut_ NetIfconfigDhcp_t* dhcp)
{
    uint32_t i;
    oserr_t  oserr;

    for (i = 0; i < dhcp->MaxInterfaces; i++) {
        __StopTimer(&dhcp->Slots[i]);
    }
    if (dhcp->Socket.Generation == 0) {
        return;
    }
    oserr = NetUdpSocketClose(dhcp->Udp, &dhcp->Socket);
    if (oserr != OS_EOK) {
        ERROR("NET-DHCP: closing the UDP socket failed: %u", oserr);
    }
    memset(&dhcp->Socket, 0, sizeof(dhcp->Socket));
}

oserr_t
NetIfconfigDhcpGetInterface(
    _In_  const NetIfconfigDhcp_t* dhcp,
    _In_  const NetInterfaceRef_t* interfaceRef,
    _Out_ NetDhcpInterfaceInfo_t*  infoOut)
{
    const NetIfconfigDhcpSlot_t* slot = __FindSlot(dhcp, interfaceRef);

    if (slot == NULL) {
        return OS_ENOENT;
    }
    NetDhcpClientGetInfo(&slot->Client, infoOut);
    return OS_EOK;
}

void
NetIfconfigDhcpGetStats(
    _In_  const NetIfconfigDhcp_t* dhcp,
    _Out_ NetDhcpStats_t*          statsOut)
{
    *statsOut = dhcp->Stats;
}
