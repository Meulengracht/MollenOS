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
 * Lifecycle reconciliation of the stack worker.
 *
 * The bridge reports the latest state of each port entry (a device and port
 * with the adapter instance behind it) as a lifecycle event. This file brings
 * the interface table in line with such an event. A logical interface is added
 * when its device and port are first seen, and it gets the adapter instance
 * attached. The adapter is detached when the instance is replaced or gone, and
 * the interface is removed on physical removal or by a command.
 *
 * The port entry of a gone instance is handed back to the bridge with
 * NetBridgeReleasePort. The bridge keeps the entry for as long as the
 * interface exists and received buffers of the instance are held.
 *
 * This is the lifecycle work source of the pass (see pass.c). It reads one
 * changed port entry from the bridge at a time and applies it.
 */

#include "core-private.h"
#include <ddk/utils.h>
#include <string.h>

static enum NetInterfaceAdapterState
__MapAdapterState(
    _In_ enum NetAdapterState state)
{
    switch (state) {
        case NET_ADAPTER_RUNNING:
            return NET_INTERFACE_ADAPTER_RUNNING;
        case NET_ADAPTER_STOPPING:
        case NET_ADAPTER_STOPPED:
            return NET_INTERFACE_ADAPTER_STOPPED;
        case NET_ADAPTER_CLOSING:
        case NET_ADAPTER_CLOSED:
        case NET_ADAPTER_FAILED:
        case NET_ADAPTER_QUARANTINED:
            return NET_INTERFACE_ADAPTER_FAILED;
        default:
            return NET_INTERFACE_ADAPTER_UNAVAILABLE;
    }
}

/**
 * Changes to one logical interface.
 */

// Detaches the adapter of an instance that is gone, tells the modules and
// reads the entry again, so the caller goes on with an entry without its
// adapter. The interface keeps its administrative state and routes, so a
// replacement driver finds them again. Frames that were queued for the old
// binding are dropped as stale.
//
// Returns OS_EOK, or the error of the detach or of reading the entry. After a
// failed read the adapter is detached, but the modules were not told.
static oserr_t
__DetachInstance(
    _In_    NetCore_t*      core,
    _InOut_ NetInterface_t* entry)
{
    oserr_t oserr;

    oserr = NetInterfaceTableDetach(core->Interfaces, &entry->Self);
    if (oserr != OS_EOK) {
        ERROR("NET-CORE: detaching the adapter of device %u port %u failed: %u",
              entry->Config.Device, entry->Config.Port, oserr);
        return oserr;
    }
    TRACE("NET-CORE: instance %llu of device %u port %u detached",
          (unsigned long long)entry->Binding.InstanceId, entry->Config.Device, entry->Config.Port);
    core->Stats.BindingsDetached++;

    oserr = NetInterfaceTableGet(core->Interfaces, &entry->Self, entry);
    if (oserr != OS_EOK) {
        ERROR("NET-CORE: reading device %u port %u after its adapter was detached failed: %u",
              entry->Config.Device, entry->Config.Port, oserr);
        return oserr;
    }
    NetCoreNotifyInterface(core, NET_INTERFACE_EVENT_DETACHED, entry);
    return OS_EOK;
}

oserr_t
NetCoreRemoveInterface(
    _In_ NetCore_t*            core,
    _In_ const NetInterface_t* entry)
{
    uint32_t removedRoutes;
    uint32_t removedAddresses;
    oserr_t  oserr;

    if (entry->Binding.InstanceId != 0) {
        return OS_EBUSY;
    }

    // Routes and addresses hold references to the interface, so they go first.
    removedRoutes = NetRouteTableRemoveInterface(core->Routes, &entry->Self);
    removedAddresses = NetAddressTableRemoveInterface(core->Addresses, &entry->Self);
    oserr = NetInterfaceTableRemove(core->Interfaces, &entry->Self);
    if (oserr != OS_EOK) {
        ERROR("NET-CORE: removing the interface of device %u port %u failed: %u",
              entry->Config.Device, entry->Config.Port, oserr);
        return oserr;
    }
    // The counts only appear in the trace, which is compiled out in release builds.
    (void)removedRoutes;
    (void)removedAddresses;
    TRACE("NET-CORE: interface of device %u port %u removed, %u routes and %u addresses dropped",
          entry->Config.Device, entry->Config.Port, removedRoutes, removedAddresses);

    // The bridge sees that the interface is gone and gives back the port
    // entry of its device and port, if a release waits for it.
    core->Stats.InterfacesRemoved++;
    NetCoreNotifyInterface(core, NET_INTERFACE_EVENT_REMOVED, entry);
    return OS_EOK;
}

// Adds the 255.255.255.255/32 route of a new Ethernet interface. The route has
// no next hop, so a limited broadcast goes out on the interface itself. Output
// selection still refuses such a send unless the socket allows broadcast. The
// route is removed with the interface, like every other route.
static oserr_t
__AddBroadcastRoute(
    _In_ NetCore_t*               core,
    _In_ const NetInterfaceRef_t* ref)
{
    static const uint8_t limitedBroadcast[NET_IPV4_SIZE] = { 255, 255, 255, 255 };
    NetRoute_t           route;

    memset(&route, 0, sizeof(route));
    NetAddressFromIpv4(limitedBroadcast, &route.Destination);
    route.PrefixLength = 32;
    route.Interface = *ref;
    return NetRouteTableAdd(core->Routes, &route);
}

// Creates the logical interface of a device and port that is seen for the first
// time. The interface starts without an adapter, and the caller attaches one.
// It gets its limited broadcast route. If that route cannot be added, the
// interface is removed again, so an Ethernet interface never exists without
// it. The next event of the port entry then tries again.
static oserr_t
__AddInterface(
    _In_  NetCore_t*                       core,
    _In_  const NetBridgeLifecycleEvent_t* event,
    _Out_ NetInterface_t*                  entryOut)
{
    NetInterfaceConfig_t config;
    NetInterfaceRef_t    ref;
    oserr_t              oserr;
    oserr_t              removeOserr;

    memset(&config, 0, sizeof(config));
    config.Kind = NET_INTERFACE_KIND_ADAPTER;
    config.Device = event->Device;
    config.Port = event->Port;
    config.Mtu = event->Mtu;
    config.Framing = NET_LINK_FRAMING_ETHERNET;
    config.ReceiveFilters = NET_RECEIVE_FILTER_UNICAST | NET_RECEIVE_FILTER_BROADCAST;
    oserr = NetInterfaceTableAdd(core->Interfaces, &config, &ref);
    if (oserr != OS_EOK) {
        ERROR("NET-CORE: adding the interface of device %u port %u failed: %u", event->Device, event->Port, oserr);
        return oserr;
    }

    oserr = __AddBroadcastRoute(core, &ref);
    if (oserr != OS_EOK) {
        ERROR("NET-CORE: adding the broadcast route of device %u port %u failed: %u",
              event->Device, event->Port, oserr);
        removeOserr = NetInterfaceTableRemove(core->Interfaces, &ref);
        if (removeOserr != OS_EOK) {
            ERROR("NET-CORE: removing the interface of device %u port %u without its broadcast route failed: %u",
                  event->Device, event->Port, removeOserr);
        }
        return oserr;
    }
    core->Stats.InterfacesAdded++;

    oserr = NetInterfaceTableGet(core->Interfaces, &ref, entryOut);
    if (oserr != OS_EOK) {
        ERROR("NET-CORE: reading the new interface of device %u port %u failed: %u",
              event->Device, event->Port, oserr);
        return oserr;
    }
    return OS_EOK;
}

// Checks that an adapter has a transmit slot for every frame the bridge may
// admit for its interface at the same time. The bridge admits by its own
// records: TxPerInterface data frames and TxControlReserve control frames per
// interface. With fewer slots than that an admitted frame can find no slot,
// and control frames are no longer sure of one while data fills the adapter.
// The adapter still works, so this only logs and counts. A slot count of zero
// means the adapter did not report one. The count is only known once the
// adapter has sized its pools, which is after it was attached, so the check
// runs each time the adapter starts running.
static void
__CheckTransmitSlots(
    _In_ NetCore_t*                       core,
    _In_ const NetBridgeLifecycleEvent_t* event)
{
    uint32_t needed = core->Config.Bridge.TxPerInterface + core->Config.Bridge.TxControlReserve;

    if (event->TxSlots == 0 || event->TxSlots >= needed) {
        return;
    }

    core->Stats.BindingsShortOfTxSlots++;
    WARNING("NET-CORE: device %u port %u has %u transmit slots, fewer than the %u frames its interface may send at once",
            event->Device, event->Port, event->TxSlots, needed);
}

// Attaches the adapter instance of an event to its interface, and reads the
// entry again so it shows the new binding.
static oserr_t
__AttachInstance(
    _In_    NetCore_t*                       core,
    _In_    const NetBridgeLifecycleEvent_t* event,
    _InOut_ NetInterface_t*                  entry)
{
    NetInterfaceAttach_t attach;
    NetBindingRef_t      binding;
    oserr_t              oserr;

    attach.InstanceId = event->InstanceId;
    attach.Mtu = event->Mtu;
    memcpy(attach.Mac, event->Mac, NET_MAC_SIZE);
    oserr = NetInterfaceTableAttach(core->Interfaces, &entry->Self, &attach, &binding);
    if (oserr != OS_EOK) {
        ERROR("NET-CORE: attaching instance %llu to device %u port %u failed: %u",
              (unsigned long long)event->InstanceId, event->Device, event->Port, oserr);
        return oserr;
    }
    core->Stats.BindingsAttached++;

    oserr = NetInterfaceTableGet(core->Interfaces, &entry->Self, entry);
    if (oserr != OS_EOK) {
        ERROR("NET-CORE: reading device %u port %u after instance %llu was attached failed: %u",
              event->Device, event->Port, (unsigned long long)event->InstanceId, oserr);
        return oserr;
    }
    NetCoreNotifyInterface(core, NET_INTERFACE_EVENT_ATTACHED, entry);
    return OS_EOK;
}

// Tells if the attached adapter of an interface can carry frames: it runs
// and has carrier. The administrative state is left out, since a module
// changes it itself and needs no event for it.
static bool
__LinkIsUp(
    _In_ const NetInterface_t* entry)
{
    return entry->Binding.InstanceId != 0 &&
           entry->Binding.CarrierUp &&
           entry->Binding.AdapterState == NET_INTERFACE_ADAPTER_RUNNING;
}

// Tells the modules that the link of an interface came up or went down, if
// the event changed it. entry is the interface as it was before the event.
// The entry is read again for the new state. This runs once per lifecycle
// event, never per packet.
static void
__NotifyLinkChange(
    _In_ NetCore_t*            core,
    _In_ const NetInterface_t* entry)
{
    NetInterface_t updated;
    oserr_t        oserr;

    oserr = NetInterfaceTableGet(core->Interfaces, &entry->Self, &updated);
    if (oserr != OS_EOK) {
        ERROR("NET-CORE: reading device %u port %u after its adapter state changed failed: %u",
              entry->Config.Device, entry->Config.Port, oserr);
        return;
    }
    if (__LinkIsUp(entry) == __LinkIsUp(&updated)) {
        return;
    }
    NetCoreNotifyInterface(
        core,
        __LinkIsUp(&updated) ? NET_INTERFACE_EVENT_LINK_UP : NET_INTERFACE_EVENT_LINK_DOWN,
        &updated
    );
}

// Copies the adapter state and the carrier of an event to the attached
// binding, and tells the modules when the link came up or went down. entry
// is the interface as it was before the event.
static void
__UpdateBindingState(
    _In_ NetCore_t*                       core,
    _In_ const NetBridgeLifecycleEvent_t* event,
    _In_ const NetInterface_t*            entry)
{
    enum NetInterfaceAdapterState adapterState = __MapAdapterState(event->State);
    NetBindingRef_t               binding;
    oserr_t                       oserr;

    oserr = NetInterfaceTableGetBinding(core->Interfaces, &entry->Self, &binding);
    if (oserr != OS_EOK) {
        ERROR("NET-CORE: reading the binding of device %u port %u failed: %u", event->Device, event->Port, oserr);
        return;
    }

    oserr = NetInterfaceTableSetAdapterState(core->Interfaces, &binding, adapterState);
    if (oserr != OS_EOK) {
        ERROR("NET-CORE: updating the adapter state of device %u port %u failed: %u",
              event->Device, event->Port, oserr);
        return;
    }

    // The adapter starts running with this event, so its pools are sized.
    if (adapterState == NET_INTERFACE_ADAPTER_RUNNING &&
        entry->Binding.AdapterState != NET_INTERFACE_ADAPTER_RUNNING) {
        __CheckTransmitSlots(core, event);
    }

    // A carrier that could not be updated still leaves the adapter state
    // changed, so the modules are told about the link either way.
    oserr = NetInterfaceTableSetCarrier(core->Interfaces, &binding, event->CarrierUp);
    if (oserr != OS_EOK) {
        ERROR("NET-CORE: updating the carrier of device %u port %u failed: %u", event->Device, event->Port, oserr);
    }
    __NotifyLinkChange(core, entry);
}

/**
 * The cases of a lifecycle event.
 */

// Asks the bridge to give back the port entry of an instance that is gone.
// The bridge keeps the entry while the interface of its device and port
// exists and while received buffers of the instance are held, and finishes
// the release itself (see NetBridgeReleasePort).
static void
__ReleasePort(
    _In_ NetCore_t*                       core,
    _In_ const NetBridgeLifecycleEvent_t* event)
{
    oserr_t oserr;

    // OS_EBUSY means the bridge waits. OS_ENOENT means the port entry has a
    // newer report, which is applied as its own event.
    oserr = NetBridgeReleasePort(core->Bridge, event);
    if (oserr != OS_EOK && oserr != OS_EBUSY && oserr != OS_ENOENT) {
        ERROR("NET-CORE: releasing port entry %u of device %u port %u failed: %u",
              event->PortIndex, event->Device, event->Port, oserr);
    }
}

// Applies a physical removal. The adapter is detached if one is attached, and
// the interface goes with its routes and addresses.
static oserr_t
__ApplyRemoval(
    _In_    NetCore_t*                       core,
    _In_    const NetBridgeLifecycleEvent_t* event,
    _InOut_ NetInterface_t*                  entry)
{
    oserr_t oserr;

    if (entry->Binding.InstanceId != 0) {
        oserr = __DetachInstance(core, entry);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }

    oserr = NetCoreRemoveInterface(core, entry);
    if (oserr != OS_EOK) {
        ERROR("NET-CORE: removing device %u port %u failed: %u", event->Device, event->Port, oserr);
        return oserr;
    }
    return OS_EOK;
}

// Applies a terminal state of an instance whose device is still present. Its
// adapter is detached, and the bridge is asked to give its port entry back.
// The bridge keeps the port entry for as long as the interface exists.
//
// existing is the interface of the device and port, or NULL if there is none.
static void
__ApplyTerminal(
    _In_     NetCore_t*                       core,
    _In_     const NetBridgeLifecycleEvent_t* event,
    _In_Opt_ const NetInterface_t*            existing)
{
    NetInterface_t detached;

    if (existing != NULL && existing->Binding.InstanceId == event->InstanceId) {
        // A failed detach is logged by the call. The release is asked for
        // either way, because the port entry is only given back after the
        // interface is removed.
        detached = *existing;
        (void)__DetachInstance(core, &detached);
    }
    __ReleasePort(core, event);
}

// Applies a state of an instance that is in use. The interface is added if the
// device and port are new, the instance is attached if the interface has no
// adapter, and the MTU, adapter state and carrier of the event are copied.
//
// existing is the interface of the device and port, or NULL if there is none.
// An existing entry is read again when the instance is attached.
static void
__ApplyInUse(
    _In_        NetCore_t*                       core,
    _In_        const NetBridgeLifecycleEvent_t* event,
    _InOut_Opt_ NetInterface_t*                  existing)
{
    NetInterface_t  added;
    NetInterface_t* entry = existing;
    oserr_t         oserr;

    // The MTU is only known after the driver reported its capabilities. An
    // instance cannot be attached before that.
    if (event->Mtu == 0 && (entry == NULL || entry->Binding.InstanceId == 0)) {
        return;
    }

    if (entry == NULL) {
        oserr = __AddInterface(core, event, &added);
        if (oserr != OS_EOK) {
            return;
        }
        // A configuration module may change the interface here. The entry is
        // read again when the instance is attached below.
        NetCoreNotifyInterface(core, NET_INTERFACE_EVENT_ADDED, &added);
        entry = &added;
    }

    if (entry->Binding.InstanceId == 0) {
        oserr = __AttachInstance(core, event, entry);
        if (oserr != OS_EOK) {
            return;
        }
    } else if (event->Mtu != 0) {
        // The adapter state and carrier do not depend on the MTU, so they are
        // still updated if this fails.
        oserr = NetInterfaceTableSetMtu(core->Interfaces, &entry->Self, event->Mtu);
        if (oserr != OS_EOK) {
            ERROR("NET-CORE: updating the MTU of device %u port %u failed: %u", event->Device, event->Port, oserr);
        }
    }
    __UpdateBindingState(core, event, entry);
}

// Applies the state that an event reports for its instance. This is the last
// step of an event, after a replaced instance was detached and a physical
// removal was applied.
//
// existing is the interface of the device and port, or NULL if there is none.
static void
__ApplyState(
    _In_        NetCore_t*                       core,
    _In_        const NetBridgeLifecycleEvent_t* event,
    _InOut_Opt_ NetInterface_t*                  existing)
{
    // The device is gone. Nothing is left that needs the port entry of a gone
    // instance, so it may be handed back.
    if (event->Removed) {
        if (NetBridgeIsTerminalState(event->State)) {
            __ReleasePort(core, event);
        }
        return;
    }

    if (NetBridgeIsTerminalState(event->State)) {
        __ApplyTerminal(core, event, existing);
        return;
    }
    __ApplyInUse(core, event, existing);
}

// Brings the interface table in line with the latest state of one port entry
// of the bridge. It adds, attaches, detaches or removes the logical interface
// as the event requires. Failures are logged, and the next event of the port
// entry is applied from scratch.
static void
__ApplyLifecycle(
    _In_ NetCore_t*                       core,
    _In_ const NetBridgeLifecycleEvent_t* event)
{
    NetInterface_t  found;
    NetInterface_t* entry = NULL;
    oserr_t         oserr;

    // The order matters. A replaced instance is detached before anything else
    // looks at the interface. A physical removal is applied before the state
    // of the event, because the event may already describe an instance that
    // was discovered after the removal.

    // entry is the interface of the device and port. It stays NULL if there
    // is none, which is a normal answer for a device that is new or gone.
    oserr = NetCoreFindInterface(core, event->Device, event->Port, 0, &found);
    if (oserr == OS_EOK) {
        entry = &found;
    } else if (oserr != OS_ENOENT) {
        ERROR("NET-CORE: looking up device %u port %u failed: %u", event->Device, event->Port, oserr);
        return;
    }

    // A different instance on the same device and port means the old one was
    // replaced. Its binding goes first, so queued work of the old instance is
    // dropped as stale and never reaches the new one.
    if (entry != NULL && entry->Binding.InstanceId != 0 && entry->Binding.InstanceId != event->InstanceId) {
        oserr = __DetachInstance(core, entry);
        if (oserr != OS_EOK) {
            return;
        }
    }

    // Without a removal to apply, the state of the event belongs to the
    // interface as it is now.
    if (!event->RemovalWaits) {
        __ApplyState(core, event, entry);
        return;
    }

    // The removal takes the interface away, if there is one. The state of the
    // event is then applied to a device and port without an interface. If it fails,
    // the removal still waits and the next event of the port entry tries again.
    if (entry != NULL) {
        oserr = __ApplyRemoval(core, event, entry);
        if (oserr != OS_EOK) {
            return;
        }
    }
    NetBridgeFinishRemoval(core->Bridge, event);
    __ApplyState(core, event, NULL);
}

// Tells if the bridge has a port entry whose state changed.
static bool
__LifecycleHasWork(
    _In_ void*    context,
    _In_ uint64_t now)
{
    NetCore_t* core = context;
    return NetBridgeLifecycleHasWork(core->Bridge);
}

// A changed port entry can be applied at once, which is time zero. The end of a pass
// visits the adapter ports and can change one after the pass has looked for work. The
// worker sees that here and does not sleep.
static uint64_t
__LifecycleNextDeadline(
    _In_ void* context)
{
    NetCore_t* core = context;
    return NetBridgeLifecycleHasWork(core->Bridge) ? 0 : NET_TIME_NONE;
}

// Reads the newest state of one changed port entry and applies it.
static void
__LifecycleRunOne(
    _In_ void*    context,
    _In_ uint64_t now)
{
    NetCore_t*                core = context;
    NetBridgeLifecycleEvent_t event;

    // OS_ENOENT only says that no port entry changed, so there is nothing to log.
    if (NetBridgeLifecycleNext(core->Bridge, &event) != OS_EOK) {
        return;
    }
    __ApplyLifecycle(core, &event);
}

void
NetCoreGetLifecycleSource(
    _In_  NetCore_t*            core,
    _Out_ NetSchedulerSource_t* sourceOut)
{
    *sourceOut = (NetSchedulerSource_t) {
        .Context = core,
        .HasWork = __LifecycleHasWork,
        .RunOne = __LifecycleRunOne,
        .NextDeadline = __LifecycleNextDeadline
    };
}
