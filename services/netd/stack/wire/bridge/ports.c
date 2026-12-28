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
 * Port entries of the bridge: the hooks that report the state, the carrier and
 * the removal of an adapter, and the functions that read those reports and give a
 * port entry back for reuse. The bridge keeps the release of an entry that cannot
 * go ahead yet and finishes it later.
 *
 * NetBridgeOnState, NetBridgeOnLink and NetBridgeOnRemoved are hooks and follow
 * the rules of the hook side (see bridge.h).
 *
 * A hook stores the newest values in the port entry and puts the entry in the
 * Lifecycle list. The lifecycle source of the stack reads them later, when the
 * session that called the hook is no longer in the middle of a step. An entry is
 * in the list at most once and only the newest values are kept, so a burst of
 * reports is read as one.
 */

#include "bridge-private.h"
#include <ddk/utils.h>
#include <string.h>

void
NetBridgePortsInit(
    _In_ NetBridge_t* bridge)
{
    uint32_t i;

    NetIndexListInit(&bridge->Lifecycle);
    for (i = 0; i < NET_BRIDGE_MAX_PORTS; i++) {
        bridge->Ports[i] = (NetBridgePort_t) { .State = NET_BRIDGE_PORT_FREE };
    }
}

// Finds the port entry that describes a device and port, or NULL if no entry
// in use has them.
static NetBridgePort_t*
__FindPort(
    _In_ NetBridge_t* bridge,
    _In_ uuid_t       device,
    _In_ uint32_t     port)
{
    uint32_t i;

    for (i = 0; i < bridge->Config.MaxPorts; i++) {
        NetBridgePort_t* entry = &bridge->Ports[i];

        if (entry->State != NET_BRIDGE_PORT_FREE && entry->Device == device && entry->Port == port) {
            return entry;
        }
    }
    return NULL;
}

// Finds the port entry of a device and port whose current instance is the
// given one, or NULL. A report of another instance belongs to a driver that
// was replaced, or to one that reported no state yet.
static NetBridgePort_t*
__FindPortInstance(
    _In_ NetBridge_t* bridge,
    _In_ uuid_t       device,
    _In_ uint32_t     port,
    _In_ uint64_t     instance)
{
    NetBridgePort_t* entry = __FindPort(bridge, device, port);

    if (entry == NULL || entry->InstanceId != instance) {
        return NULL;
    }
    return entry;
}

// Finds the port entry of a device and port, or takes a free entry for it. Returns
// NULL if every entry is in use.
static NetBridgePort_t*
__FindOrTakePort(
    _In_ NetBridge_t* bridge,
    _In_ uuid_t       device,
    _In_ uint32_t     port)
{
    NetBridgePort_t* entry;
    uint32_t         i;

    entry = __FindPort(bridge, device, port);
    if (entry != NULL) {
        return entry;
    }

    for (i = 0; i < bridge->Config.MaxPorts; i++) {
        entry = &bridge->Ports[i];
        if (entry->State == NET_BRIDGE_PORT_FREE) {
            entry->State = NET_BRIDGE_PORT_REFUSING;
            entry->Device = device;
            entry->Port = port;
            return entry;
        }
    }
    return NULL;
}

// Finishes a report. The port entry goes in the lifecycle list, unless it is there
// already. The newest values are always in the entry, so it needs no second place.
//
// A release that waits was asked for before this report, so it ends here. If the
// newest state is terminal too, the stack asks again when it applies the report.
static void
__QueuePort(
    _In_ NetBridge_t*     bridge,
    _In_ NetBridgePort_t* entry)
{
    entry->Release = NET_BRIDGE_PORT_RELEASE_NONE;
    if (entry->Queued) {
        return;
    }
    entry->Queued = true;
    NetIndexListAppend(&bridge->Lifecycle, bridge->LifecycleLinks, (uint32_t)(entry - bridge->Ports));
}

void
NetBridgeOnState(
    _In_ void*                     context,
    _In_ uuid_t                    device,
    _In_ uint32_t                  port,
    _In_ uint64_t                  instance,
    _In_ const NetAdapterStatus_t* status)
{
    NetBridge_t*     bridge = context;
    NetBridgePort_t* entry;

    entry = __FindOrTakePort(bridge, device, port);
    if (entry == NULL) {
        bridge->Worker.LifecycleDropped++;
        ERROR("NET-BRIDGE: no port entry left for device %u port %u", device, port);
        return;
    }

    // A running adapter is the only one that gets packets. Any other state,
    // and so every terminal one, stops admission at once. An instance whose
    // device was reported as removed stays refused, even if it reports that it
    // is running.
    if (status->State == NET_ADAPTER_RUNNING &&
        (entry->InstanceId != instance || !entry->PublishedRemoved)) {
        entry->State = NET_BRIDGE_PORT_ACCEPTING;
    } else {
        entry->State = NET_BRIDGE_PORT_REFUSING;
    }

    if (entry->InstanceId != instance) {
        entry->InstanceId = instance;
        entry->PublishedRemoved = false;
        // The carrier of a new instance is not known until it reports one.
        entry->PublishedCarrier = false;
    }
    entry->PublishedState = status->State;
    entry->PublishedMtu = status->Mtu;
    entry->PublishedTxSlots = status->TxSlots;
    memcpy(entry->PublishedMac, status->Mac, NET_MAC_SIZE);

    __QueuePort(bridge, entry);
}

void
NetBridgeOnLink(
    _In_ void*                             context,
    _In_ uuid_t                            device,
    _In_ uint32_t                          port,
    _In_ uint64_t                          instance,
    _In_ const struct ctt_netadapter_link* link)
{
    NetBridge_t*     bridge = context;
    NetBridgePort_t* entry;

    // The state of an instance is always reported before its first link. A
    // report of any other instance than the current one belongs to a driver
    // that was replaced and must not change the carrier of its successor.
    entry = __FindPortInstance(bridge, device, port, instance);
    if (entry == NULL) {
        bridge->Worker.LifecycleDropped++;
        return;
    }

    entry->PublishedCarrier = link->status == CTT_NETADAPTER_LINK_STATUS_UP;
    __QueuePort(bridge, entry);
}

void
NetBridgeOnRemoved(
    _In_ void*    context,
    _In_ uuid_t   device,
    _In_ uint32_t port,
    _In_ uint64_t instance)
{
    NetBridge_t*     bridge = context;
    NetBridgePort_t* entry;

    // A removal of an instance that the port entry does not describe has
    // nothing to remove here.
    entry = __FindPortInstance(bridge, device, port, instance);
    if (entry == NULL) {
        return;
    }

    entry->State = NET_BRIDGE_PORT_REFUSING;
    entry->PublishedRemoved = true;
    entry->RemovalWaits = true;
    __QueuePort(bridge, entry);
}

oserr_t
NetBridgePortAdmitRx(
    _In_  NetBridge_t* bridge,
    _In_  uuid_t       device,
    _In_  uint32_t     port,
    _In_  uint64_t     instance,
    _Out_ uint32_t*    portIndexOut)
{
    NetBridgePort_t* entry;

    entry = __FindPortInstance(bridge, device, port, instance);
    if (entry == NULL || entry->State != NET_BRIDGE_PORT_ACCEPTING) {
        return OS_ENOENT;
    }

    if (entry->ReturnFailedInstance == instance) {
        return OS_ENOTCONNECTED;
    }
    *portIndexOut = (uint32_t)(entry - bridge->Ports);
    return OS_EOK;
}

void
NetBridgePortAddRxRecord(
    _In_ NetBridge_t* bridge,
    _In_ uint32_t     portIndex)
{
    bridge->Ports[portIndex].LiveRecords++;
}

void
NetBridgePortRemoveRxRecord(
    _In_ NetBridge_t* bridge,
    _In_ uint32_t     portIndex)
{
    bridge->Ports[portIndex].LiveRecords--;
}

void
NetBridgePortRefuseInstance(
    _In_ NetBridge_t* bridge,
    _In_ uint32_t     portIndex,
    _In_ uint64_t     instance)
{
    bridge->Ports[portIndex].ReturnFailedInstance = instance;
}

bool
NetBridgeLifecycleHasWork(
    _In_ NetBridge_t* bridge)
{
    return bridge->Lifecycle.Head != NET_SLOT_NONE;
}

oserr_t
NetBridgeLifecycleNext(
    _In_  NetBridge_t*               bridge,
    _Out_ NetBridgeLifecycleEvent_t* lifecycleOut)
{
    NetBridgePort_t* entry;
    uint32_t         portIndex;

    portIndex = bridge->Lifecycle.Head;
    if (portIndex == NET_SLOT_NONE) {
        return OS_ENOENT;
    }
    NetIndexListRemove(&bridge->Lifecycle, bridge->LifecycleLinks, portIndex);

    entry = &bridge->Ports[portIndex];
    entry->Queued = false;

    lifecycleOut->PortIndex = portIndex;
    lifecycleOut->Device = entry->Device;
    lifecycleOut->Port = entry->Port;
    lifecycleOut->InstanceId = entry->InstanceId;
    lifecycleOut->State = entry->PublishedState;
    lifecycleOut->Mtu = entry->PublishedMtu;
    lifecycleOut->TxSlots = entry->PublishedTxSlots;
    memcpy(lifecycleOut->Mac, entry->PublishedMac, NET_MAC_SIZE);
    lifecycleOut->CarrierUp = entry->PublishedCarrier;
    lifecycleOut->Removed = entry->PublishedRemoved;
    lifecycleOut->RemovalWaits = entry->RemovalWaits;
    return OS_EOK;
}

void
NetBridgeFinishRemoval(
    _In_ NetBridge_t*                     bridge,
    _In_ const NetBridgeLifecycleEvent_t* event)
{
    bridge->Ports[event->PortIndex].RemovalWaits = false;
}

/**
 * Giving port entries back.
 */

// Tells if the release of a port entry cannot go ahead yet. It waits while the
// stack has an interface for the device and port, so a later physical removal can
// still find the entry. It also waits while a received buffer of the entry is held,
// since the buffer must find its entry again.
static bool
__MustReleaseWait(
    _In_ NetBridge_t*     bridge,
    _In_ NetBridgePort_t* entry)
{
    NetInterfaceRef_t interfaceRef;
    oserr_t           oserr;

    // Only OS_ENOENT says that the interface is gone. Any other answer keeps
    // the entry.
    oserr = NetInterfaceTableFind(bridge->Interfaces, entry->Device, entry->Port, &interfaceRef);
    if (oserr != OS_ENOENT) {
        return true;
    }
    return entry->LiveRecords != 0;
}

// Frees a port entry, with everything it knew about its device and port. The next
// device can take it. The entry must be in no list, and no received buffer of it may
// be held.
static void
__FreePort(
    _In_ NetBridgePort_t* entry)
{
    *entry = (NetBridgePort_t) { .State = NET_BRIDGE_PORT_FREE };
}

oserr_t
NetBridgeReleasePort(
    _In_ NetBridge_t*                     bridge,
    _In_ const NetBridgeLifecycleEvent_t* event)
{
    NetBridgePort_t* entry;

    if (event == NULL) {
        return OS_EINVALPARAMS;
    }

    if (event->PortIndex >= bridge->Config.MaxPorts || !NetBridgeIsTerminalState(event->State)) {
        return OS_EINVALPARAMS;
    }

    // The event must be the last one that was read from the entry. An entry in the
    // lifecycle list has a newer report, which is applied as its own event.
    entry = &bridge->Ports[event->PortIndex];
    if (entry->State == NET_BRIDGE_PORT_FREE || entry->Queued ||
        entry->InstanceId != event->InstanceId || entry->PublishedState != event->State) {
        return OS_ENOENT;
    }

    if (__MustReleaseWait(bridge, entry)) {
        entry->Release = NET_BRIDGE_PORT_RELEASE_WAITING;
        return OS_EBUSY;
    }
    __FreePort(entry);
    return OS_EOK;
}

void
NetBridgeReleaseDrainedPorts(
    _In_ NetBridge_t* bridge)
{
    uint32_t i;

    for (i = 0; i < bridge->Config.MaxPorts; i++) {
        NetBridgePort_t* entry = &bridge->Ports[i];

        if (entry->Release == NET_BRIDGE_PORT_RELEASE_WAITING && !__MustReleaseWait(bridge, entry)) {
            __FreePort(entry);
        }
    }
}
