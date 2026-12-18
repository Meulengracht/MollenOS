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
 * ARP for IPv4 over Ethernet. See arp.h for what the module does. The entries
 * it learns are kept by the neighbor cache (output/neighbor.h).
 */

#include "arp.h"
#include <ddk/byteorder.h>
#include <ddk/utils.h>
#include <stdlib.h>
#include <string.h>

// The fixed values of an ARP packet for IPv4 over Ethernet (RFC 826).
#define __ARP_SIZE              28
#define __ARP_HARDWARE_ETHERNET 1
#define __ARP_OPERATION_REQUEST 1
#define __ARP_OPERATION_REPLY   2

// Where the fields are in the packet, in bytes from its start.
#define __ARP_OFFSET_HARDWARE        0
#define __ARP_OFFSET_PROTOCOL        2
#define __ARP_OFFSET_HARDWARE_SIZE   4
#define __ARP_OFFSET_PROTOCOL_SIZE   5
#define __ARP_OFFSET_OPERATION       6
#define __ARP_OFFSET_SENDER_LINK     8
#define __ARP_OFFSET_SENDER_ADDRESS  14
#define __ARP_OFFSET_TARGET_LINK     18
#define __ARP_OFFSET_TARGET_ADDRESS  24

// The generation of the neighbor that the limited broadcast address resolves
// to. The neighbor cache starts its own generations at 1 (see neighbor.c), and
// the broadcast mapping never changes, so one fixed value is enough.
#define __BROADCAST_GENERATION 0

static const uint8_t g_broadcastLink[NET_MAC_SIZE] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
static const uint8_t g_unknownLink[NET_MAC_SIZE] = { 0 };

// Whether the module takes new work. A module never leaves QUIESCED.
enum __ArpState {
    ARP_RUNNING = 0,
    ARP_QUIESCED
};

struct NetArp {
    NetModuleServices_t Services;
    enum __ArpState     State;
    NetNeighborCache_t* Cache;
    // The counters of ARP itself. NetArpGetStats adds those of the cache.
    NetArpStats_t       Stats;
};

// The fields of a received ARP packet that the module uses.
typedef struct __ArpMessage {
    uint16_t Operation;
    uint8_t  SenderLink[NET_MAC_SIZE];
    uint8_t  SenderAddress[NET_IPV4_SIZE];
    uint8_t  TargetAddress[NET_IPV4_SIZE];
} __ArpMessage_t;

/**
 * Sending.
 */

// Writes one ARP message and sends it on the adapter binding. ARP is control
// traffic, so the frame is admitted as a control frame. The stack writes the
// frame straight into a transmit slot of the adapter, so no packet is made.
static oserr_t
__Send(
    _In_ NetArp_t*              arp,
    _In_ const NetBindingRef_t* binding,
    _In_ const uint8_t*         frameDestination,
    _In_ uint16_t               operation,
    _In_ const uint8_t*         senderLink,
    _In_ const uint8_t*         senderAddress,
    _In_ const uint8_t*         targetLink,
    _In_ const uint8_t*         targetAddress)
{
    uint8_t              message[__ARP_SIZE] = { 0 };
    NetEthernetMessage_t linkFrame;
    oserr_t              oserr;

    DDKWriteBe16(&message[__ARP_OFFSET_HARDWARE], __ARP_HARDWARE_ETHERNET);
    DDKWriteBe16(&message[__ARP_OFFSET_PROTOCOL], NET_ETHERTYPE_IPV4);
    message[__ARP_OFFSET_HARDWARE_SIZE] = NET_MAC_SIZE;
    message[__ARP_OFFSET_PROTOCOL_SIZE] = NET_IPV4_SIZE;
    DDKWriteBe16(&message[__ARP_OFFSET_OPERATION], operation);
    memcpy(&message[__ARP_OFFSET_SENDER_LINK], senderLink, NET_MAC_SIZE);
    memcpy(&message[__ARP_OFFSET_SENDER_ADDRESS], senderAddress, NET_IPV4_SIZE);
    memcpy(&message[__ARP_OFFSET_TARGET_LINK], targetLink, NET_MAC_SIZE);
    memcpy(&message[__ARP_OFFSET_TARGET_ADDRESS], targetAddress, NET_IPV4_SIZE);

    // The message fills the frame after the Ethernet header. It is 28 bytes,
    // so the frame is shorter than Ethernet allows, and the driver of the
    // adapter fills it up when it sends it.
    linkFrame = (NetEthernetMessage_t) {
        .Destination = frameDestination,
        .Source = senderLink,
        .EtherType = NET_ETHERTYPE_ARP,
        .Bytes = message,
        .Length = sizeof(message)
    };
    oserr = arp->Services.SendLinkFrame(
        arp->Services.CoreContext,
        binding,
        NET_PACKET_CLASS_CONTROL,
        &linkFrame
    );
    if (oserr != OS_EOK) {
        // OS_EBUSY is normal while the adapter has no room. A request is sent
        // again by its timer, and the peer repeats a request it got no reply to.
        arp->Stats.TransmitFailures++;
        return oserr;
    }
    return OS_EOK;
}

// Sends a request for an address on an interface. See NetNeighborSendRequest_t.
// The interface, its binding and the source address are looked up every time,
// since they may have changed since the last request.
static oserr_t
__SendRequest(
    _In_ void*                    context,
    _In_ uint64_t                 now,
    _In_ const NetInterfaceRef_t* interfaceRef,
    _In_ const NetAddress_t*      address)
{
    NetArp_t*         arp = context;
    NetInterface_t    interface;
    NetBindingRef_t   binding;
    NetAddressEntry_t source;
    oserr_t           oserr;

    oserr = NetInterfaceTableGet(arp->Services.Interfaces, interfaceRef, &interface);
    if (oserr != OS_EOK) {
        return oserr;
    }
    oserr = NetInterfaceTableGetBinding(arp->Services.Interfaces, interfaceRef, &binding);
    if (oserr != OS_EOK) {
        return oserr;
    }
    oserr = NetAddressTableSelectSource(arp->Services.Addresses, interfaceRef, address, NULL, now, &source);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = __Send(arp, &binding, g_broadcastLink, __ARP_OPERATION_REQUEST, interface.Config.Mac,
                   source.Value.Address.Bytes, g_unknownLink, address->Bytes);
    if (oserr != OS_EOK) {
        return oserr;
    }
    arp->Stats.RequestsSent++;
    return OS_EOK;
}

/**
 * Receiving.
 */

// Reads an ARP packet and checks that it is ARP for IPv4 over Ethernet.
static oserr_t
__ReadMessage(
    _In_  NetArp_t*                  arp,
    _In_  const NetPacketRef_t*      packet,
    _In_  const NetEthernetHeader_t* header,
    _Out_ __ArpMessage_t*            messageOut)
{
    uint8_t raw[__ARP_SIZE];
    oserr_t oserr;

    if (header->PayloadLength < __ARP_SIZE) {
        return OS_EPROTOCOL;
    }
    oserr = NetPacketCopyTo(arp->Services.Packets, packet, header->PayloadOffset, __ARP_SIZE, raw,
                            sizeof(raw));
    if (oserr != OS_EOK) {
        ERROR("NET-ARP: reading a checked ARP packet failed: %u", oserr);
        return oserr;
    }

    if (DDKReadBe16(&raw[__ARP_OFFSET_HARDWARE]) != __ARP_HARDWARE_ETHERNET ||
        DDKReadBe16(&raw[__ARP_OFFSET_PROTOCOL]) != NET_ETHERTYPE_IPV4 ||
        raw[__ARP_OFFSET_HARDWARE_SIZE] != NET_MAC_SIZE || raw[__ARP_OFFSET_PROTOCOL_SIZE] != NET_IPV4_SIZE) {
        return OS_EPROTOCOL;
    }

    messageOut->Operation = DDKReadBe16(&raw[__ARP_OFFSET_OPERATION]);
    if (messageOut->Operation != __ARP_OPERATION_REQUEST && messageOut->Operation != __ARP_OPERATION_REPLY) {
        return OS_EPROTOCOL;
    }
    memcpy(messageOut->SenderLink, &raw[__ARP_OFFSET_SENDER_LINK], NET_MAC_SIZE);
    memcpy(messageOut->SenderAddress, &raw[__ARP_OFFSET_SENDER_ADDRESS], NET_IPV4_SIZE);
    memcpy(messageOut->TargetAddress, &raw[__ARP_OFFSET_TARGET_ADDRESS], NET_IPV4_SIZE);

    // A group address cannot be the link address of one host.
    if ((messageOut->SenderLink[0] & 0x01) != 0) {
        return OS_EPROTOCOL;
    }
    return OS_EOK;
}

// Finds the interface a frame arrived on and the binding a reply is sent
// through. The adapter that delivered the frame must still be attached, and
// the interface must be up (see NetInterfaceTableGetArrival).
static oserr_t
__ArrivalInterface(
    _In_  NetArp_t*             arp,
    _In_  const NetPacketRef_t* packet,
    _Out_ NetInterface_t*       interfaceOut,
    _Out_ NetBindingRef_t*      bindingOut)
{
    oserr_t oserr;

    // An error is the normal answer for an interface that was removed, that
    // lost the adapter the frame came through, or that is down. A frame that
    // could not be read is logged by NetInterfaceTableGetArrival.
    oserr = NetInterfaceTableGetArrival(arp->Services.Interfaces, arp->Services.Packets, packet, interfaceOut);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // The interface was just found with its adapter attached, so it has a
    // binding. A failure here means the interface table is inconsistent.
    oserr = NetInterfaceTableGetBinding(arp->Services.Interfaces, &interfaceOut->Self, bindingOut);
    if (oserr != OS_EOK) {
        ERROR("NET-ARP: reading the binding of the interface an ARP frame arrived on failed: %u", oserr);
        return oserr;
    }
    return OS_EOK;
}

// Reads one received ARP frame, remembers its sender where that is allowed,
// and answers a request for an address of this host. Every frame is counted
// once in Received, and then as a request, as a reply or in one of the Dropped
// counters. See NetArpStats_t.
static void
__HandleFrame(
    _In_ NetArp_t*                  arp,
    _In_ uint64_t                   now,
    _In_ const NetPacketRef_t*      packet,
    _In_ const NetEthernetHeader_t* header)
{
    __ArpMessage_t    message;
    NetInterface_t    interface;
    NetBindingRef_t   binding;
    NetAddressEntry_t assigned;
    NetAddress_t      sender;
    NetAddress_t      target;
    bool              forThisHost;

    arp->Stats.Received++;
    if (arp->State != ARP_RUNNING) {
        arp->Stats.DroppedQuiesced++;
        return;
    }
    if (__ReadMessage(arp, packet, header, &message) != OS_EOK) {
        arp->Stats.DroppedMalformed++;
        return;
    }
    if (__ArrivalInterface(arp, packet, &interface, &binding) != OS_EOK) {
        arp->Stats.DroppedInterface++;
        return;
    }
    if (memcmp(message.SenderLink, interface.Config.Mac, NET_MAC_SIZE) == 0) {
        arp->Stats.DroppedOwn++;
        return;
    }

    NetAddressFromIpv4(message.SenderAddress, &sender);
    NetAddressFromIpv4(message.TargetAddress, &target);
    if (message.Operation == __ARP_OPERATION_REQUEST) {
        arp->Stats.RequestsReceived++;
    } else {
        arp->Stats.RepliesReceived++;
    }

    // Another host uses an address of this host as its own. Nothing is
    // learned from it and it gets no answer. Defending the address is not
    // done yet. OS_ENOENT is the normal answer for the address of a peer.
    if (NetAddressTableFindLocal(arp->Services.Addresses, &sender, &assigned) == OS_EOK) {
        arp->Stats.Conflicts++;
        return;
    }

    forThisHost = NetAddressTableIsAssignedTo(arp->Services.Addresses, &target, &interface.Self, now);
    // A sender without an address of its own is probing (RFC 5227). It is
    // answered below but not remembered.
    if (NetAddressIsUnicast(&sender)) {
        // The sender is remembered (RFC 826, "Packet Reception"). An entry that
        // exists is always brought up to date. A new entry is only made for a
        // sender that asked for this host, so that the traffic of other hosts
        // on the link cannot fill the cache. A sender that the cache refuses
        // is counted there, and still gets its reply.
        NetNeighborCacheLearn(arp->Cache, now, &interface.Self, &sender, message.SenderLink, forThisHost);
    }

    if (message.Operation == __ARP_OPERATION_REQUEST && forThisHost) {
        // A failure is counted by __Send. The peer asks again.
        if (__Send(arp, &binding, message.SenderLink, __ARP_OPERATION_REPLY, interface.Config.Mac,
                   message.TargetAddress, message.SenderLink, message.SenderAddress) == OS_EOK) {
            arp->Stats.RepliesSent++;
        }
    }
}

// Handles one received ARP frame. See NetEthernetHandler_t. The packet is
// always released.
static void
__Receive(
    _In_    void*                      context,
    _In_    uint64_t                   now,
    _In_    NetPacketContext_t*        packets,
    _InOut_ NetPacketRef_t*            packet,
    _In_    const NetEthernetHeader_t* header)
{
    NetArp_t* arp = context;

    // Everything is copied out of the frame, so the receive buffer goes back
    // to the adapter as soon as the frame is handled.
    __HandleFrame(arp, now, packet, header);
    NetPacketDiscard(packets, packet, "NET-ARP", "a received ARP frame");
}

/**
 * Resolving for the output engine.
 */

// Gives the link address of a next hop. See NetOutputResolve_t.
// Returns OS_ENOTCONNECTED after the module was quiesced, OS_EOK with the
// Ethernet broadcast address for 255.255.255.255, OS_ENOTSUPPORTED for any
// other address that is not unicast IPv4, and otherwise the result of
// NetNeighborCacheResolve.
static oserr_t
__Resolve(
    _In_  void*                    context,
    _In_  uint64_t                 now,
    _In_  const NetInterfaceRef_t* interfaceRef,
    _In_  const NetAddress_t*      nextHop,
    _Out_ NetNeighbor_t*           neighborOut)
{
    NetArp_t*    arp = context;
    NetAddress_t address;

    if (arp->State != ARP_RUNNING) {
        return OS_ENOTCONNECTED;
    }
    if (nextHop->Family != NET_FAMILY_IPV4 || !NetAddressIsUnicast(nextHop)) {
        // The limited broadcast reaches every host on the link, so its link
        // address is the Ethernet broadcast address (RFC 894). The mapping
        // never changes, so the neighbor has a fixed generation. It is
        // checked here, after the unicast test failed, so a unicast next hop
        // pays nothing for it.
        if (NetAddressIsLimitedBroadcast(nextHop)) {
            memcpy(neighborOut->LinkAddress, g_broadcastLink, NET_MAC_SIZE);
            neighborOut->Generation = __BROADCAST_GENERATION;
            arp->Stats.Broadcasts++;
            return OS_EOK;
        }
        return OS_ENOTSUPPORTED;
    }

    // The cache compares whole address values. The value is made from the
    // four address bytes alone, the same way as the sender of a received
    // message, so both name the same entry.
    NetAddressFromIpv4(nextHop->Bytes, &address);
    return NetNeighborCacheResolve(arp->Cache, now, interfaceRef, &address, neighborOut);
}

/**
 * Timers, interface events and the lifetime of the module.
 */

// The timers of the module are those of its neighbor cache. See
// NetModule_t.OnTimer.
static void
__OnTimer(
    _In_ void*                  context,
    _In_ uint64_t               now,
    _In_ const NetTimerEvent_t* event)
{
    NetArp_t* arp = context;

    NetNeighborCacheOnTimer(arp->Cache, now, event);
}

// Drops the entries of an interface whose adapter or which itself is gone.
// The link behind a new adapter may hold other hosts, so nothing that was
// learned through the old one is kept. Senders that waited for one of the
// entries notice the change of the interface themselves.
static void
__OnInterfaceEvent(
    _In_ void*                      context,
    _In_ uint64_t                   now,
    _In_ const NetInterfaceEvent_t* event)
{
    NetArp_t* arp = context;

    if (event->Kind != NET_INTERFACE_EVENT_DETACHED && event->Kind != NET_INTERFACE_EVENT_REMOVED) {
        return;
    }
    NetNeighborCacheFlushInterface(arp->Cache, &event->Interface.Self);
}

// Stops the module for shutdown: it drops every cache entry, cancels its
// timers and refuses new work from then on. See NetModule_t.Quiesce.
static void
__Quiesce(
    _In_ void* context)
{
    NetArp_t* arp = context;

    arp->State = ARP_QUIESCED;
    NetNeighborCacheFlushAll(arp->Cache);
}

// Tells if the module holds no cache entry and no timer.
static bool
__IsIdle(
    _In_ void* context)
{
    NetArp_t* arp = context;
    return NetNeighborCacheGetCount(arp->Cache) == 0;
}

static void
__Destroy(
    _In_ void* context)
{
    NetArp_t* arp = context;

    NetNeighborCacheDestroy(arp->Cache);
    free(arp);
}

// Allocates the module and its cache.
static oserr_t
__Create(
    _In_  const NetModuleServices_t* services,
    _In_  const NetArpConfig_t*      config,
    _Out_ NetArp_t**                 arpOut)
{
    NetNeighborCacheSetup_t setup;
    NetArp_t*               arp;
    oserr_t                 oserr;

    arp = calloc(1, sizeof(NetArp_t));
    if (arp == NULL) {
        ERROR("NET-ARP: failed to allocate the ARP module");
        return OS_EOOM;
    }

    setup = (NetNeighborCacheSetup_t) {
        .Config = *config,
        .Timers = services->Timers,
        .Output = services->Output,
        .SendRequest = __SendRequest,
        .Context = arp
    };
    oserr = NetNeighborCacheCreate(&setup, &arp->Cache);
    if (oserr != OS_EOK) {
        ERROR("NET-ARP: creating the neighbor cache failed: %u", oserr);
        free(arp);
        return oserr;
    }
    arp->Services = *services;
    arp->State = ARP_RUNNING;
    *arpOut = arp;
    return OS_EOK;
}

oserr_t
NetArpAdd(
    _In_  const NetModuleServices_t* services,
    _In_  const NetArpConfig_t*      config,
    _Out_ NetArp_t**                 arpOut)
{
    static const uint16_t etherTypes[] = { NET_ETHERTYPE_ARP };
    NetModule_t           module;
    NetArp_t*             arp;
    uint32_t              moduleNumber;
    oserr_t               oserr;

    if (services == NULL || config == NULL || arpOut == NULL) {
        return OS_EINVALPARAMS;
    }
    oserr = __Create(services, config, &arp);
    if (oserr != OS_EOK) {
        return oserr;
    }

    memset(&module, 0, sizeof(module));
    module.Name = "arp";
    module.Context = arp;
    module.EtherTypes = etherTypes;
    module.EtherTypeCount = 1;
    module.Receive = __Receive;
    module.OnTimer = __OnTimer;
    module.OnInterfaceEvent = __OnInterfaceEvent;
    module.Quiesce = __Quiesce;
    module.IsIdle = __IsIdle;
    module.Destroy = __Destroy;
    oserr = services->AddModule(services->CoreContext, &module, &moduleNumber);
    if (oserr != OS_EOK) {
        // A refused module was not touched by the stack, so it is freed here.
        ERROR("NET-ARP: adding the ARP module to the stack failed: %u", oserr);
        __Destroy(arp);
        return oserr;
    }
    NetNeighborCacheSetModule(arp->Cache, moduleNumber);

    // From here on the stack frees the module. A failure below is reported,
    // and the module stays with the stack.
    oserr = NetOutputSetResolver(services->Output, NET_FAMILY_IPV4, __Resolve, arp);
    if (oserr != OS_EOK) {
        ERROR("NET-ARP: setting the IPv4 neighbor resolver failed: %u", oserr);
        return oserr;
    }
    *arpOut = arp;
    return OS_EOK;
}

void
NetArpGetStats(
    _In_  NetArp_t*      arp,
    _Out_ NetArpStats_t* statsOut)
{
    NetNeighborStats_t cache;

    NetNeighborCacheGetStats(arp->Cache, &cache);
    *statsOut = arp->Stats;
    statsOut->Resolved = cache.Resolved;
    statsOut->Unanswered = cache.Unanswered;
    statsOut->CacheRefused = cache.Refused;
    statsOut->Evicted = cache.Evicted;
    statsOut->Neighbors = NetNeighborCacheGetCount(arp->Cache);
}
