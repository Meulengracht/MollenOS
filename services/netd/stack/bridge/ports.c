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
 * the removal of an adapter, and the worker functions that read those reports
 * and give a port entry back for reuse. The bridge keeps the release of an
 * entry that cannot go ahead yet and finishes it later.
 *
 * NetBridgeOnState, NetBridgeOnLink and NetBridgeOnRemoved are hooks and follow
 * the rules of the hook side (see bridge.h). The other functions run on the
 * stack worker.
 *
 * The hook side publishes the newest values of a port entry under a new
 * revision and queues the index of the entry. The stack worker reads a copy
 * that is known to be whole. Only the newest values are kept, so a burst of
 * reports cannot fill the queue.
 */

#include "bridge-private.h"
#include <ddk/utils.h>

// Lifecycle tests publish another state while the worker is reading a port
// entry.
#ifdef NET_CORE_TEST_HOOKS
void (*NetBridgeTestAfterDequeue)(void);
void (*NetBridgeTestAfterSnapshot)(void);
#endif

void
NetBridgePortsInit(
    _In_ NetBridge_t* bridge)
{
    uint32_t i;

    for (i = 0; i < NET_BRIDGE_MAX_PORTS; i++) {
        NetBridgePort_t* entry = &bridge->Ports[i];

        entry->State = NET_BRIDGE_PORT_FREE;
        entry->InstanceId = 0;
        atomic_init(&entry->Device, 0);
        atomic_init(&entry->Port, 0);
        atomic_init(&entry->Revision, 0);
        atomic_init(&entry->PublishedInstance, 0);
        atomic_init(&entry->PublishedState, 0);
        atomic_init(&entry->PublishedMtu, 0);
        atomic_init(&entry->PublishedTxSlots, 0);
        atomic_init(&entry->PublishedMac, 0);
        atomic_init(&entry->PublishedCarrier, 0);
        atomic_init(&entry->PublishedRemoved, false);
        atomic_init(&entry->RemovalRevision, 0);
        atomic_init(&entry->Queued, false);
        atomic_init(&entry->ReturnFailedInstance, 0);
        atomic_init(&entry->LiveRecords, 0);
        atomic_init(&entry->ReleaseRevision, 0);
        entry->Release = (NetBridgePortRelease_t) { .State = NET_BRIDGE_PORT_RELEASE_NONE };
    }
}

// Frees the port entries that the stack worker has finished with. An entry is
// free again when its release names the revision that is still the current
// one, and no received buffer of it is held. This makes the limit a limit of
// concurrent interfaces, not of all the devices that ever existed.
static void
__FreeReleasedPorts(
    _In_ NetBridge_t* bridge)
{
    uint32_t i;

    for (i = 0; i < bridge->Config.MaxPorts; i++) {
        NetBridgePort_t* entry = &bridge->Ports[i];
        uint64_t         released = atomic_load(&entry->ReleaseRevision);

        if (entry->State != NET_BRIDGE_PORT_FREE &&
            released != 0 && released == atomic_load(&entry->Revision) &&
            atomic_load(&entry->LiveRecords) == 0) {
            entry->State = NET_BRIDGE_PORT_FREE;
            entry->InstanceId = 0;
            atomic_store(&entry->ReturnFailedInstance, 0);
            atomic_store(&entry->ReleaseRevision, 0);
        }
    }
}

// Finds the port entry that describes a device and port, or NULL if no entry
// in use has them. Hook side only.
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
// was replaced, or to one the hook side does not know yet. Hook side only.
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

// Finds the port entry of a device and port, or takes a free entry for it.
// Released entries are freed first, so a device that comes back does not keep
// using an entry that the stack worker has given up. A new entry gets its
// device and port with the first revision that is published.
static NetBridgePort_t*
__FindOrTakePort(
    _In_ NetBridge_t* bridge,
    _In_ uuid_t       device,
    _In_ uint32_t     port)
{
    NetBridgePort_t* entry;
    uint32_t         i;

    __FreeReleasedPorts(bridge);

    entry = __FindPort(bridge, device, port);
    if (entry != NULL) {
        return entry;
    }

    for (i = 0; i < bridge->Config.MaxPorts; i++) {
        entry = &bridge->Ports[i];
        if (entry->State == NET_BRIDGE_PORT_FREE) {
            entry->State = NET_BRIDGE_PORT_REFUSING;
            return entry;
        }
    }
    return NULL;
}

// Packs a hardware address into one value, first byte highest, so it can be
// published as a single atomic.
static uint64_t
__PackMac(
    _In_ const uint8_t* mac)
{
    uint64_t packed = 0;
    uint32_t i;

    for (i = 0; i < NET_MAC_SIZE; i++) {
        packed = (packed << 8) | mac[i];
    }
    return packed;
}

// Reverses __PackMac.
static void
__UnpackMac(
    _In_  uint64_t packed,
    _Out_ uint8_t* mac)
{
    uint32_t i;

    for (i = 0; i < NET_MAC_SIZE; i++) {
        mac[NET_MAC_SIZE - 1 - i] = (uint8_t)(packed >> (8 * i));
    }
}

// Starts a new revision of a port entry. The revision becomes odd, which
// tells a reader that the values are being written. The caller stores the
// values next and then calls __PublishEnd with the revision.
//
// Returns false if the revision cannot grow any more. The bridge is then
// faulted and nothing was changed.
static bool
__PublishBegin(
    _In_  NetBridge_t*     bridge,
    _In_  NetBridgePort_t* entry,
    _Out_ uint64_t*        revisionOut)
{
    uint64_t sequence = atomic_load_explicit(&entry->Revision, memory_order_relaxed);

    if (sequence > UINT64_MAX - 2) {
        NetBridgeFault(bridge, "port revision exhausted");
        return false;
    }

    atomic_store_explicit(&entry->Revision, sequence + 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);

    *revisionOut = sequence + 2;
    return true;
}

// Ends a revision. The revision becomes even again, and the release ordering
// makes the values that were stored since __PublishBegin visible to a reader
// that sees the new revision.
static void
__PublishEnd(
    _In_ NetBridgePort_t* entry,
    _In_ uint64_t         revision)
{
    atomic_store_explicit(&entry->Revision, revision, memory_order_release);
}

// Queues the port entry for the worker, unless it is already queued. The
// newest values are always in the port entry, so a queued port entry needs no
// second place in the queue.
static void
__QueuePort(
    _In_ NetBridge_t*     bridge,
    _In_ NetBridgePort_t* entry)
{
    if (!atomic_exchange(&entry->Queued, true)) {
        if (!NetBridgePushRecord(bridge, &bridge->Lifecycle, (uint32_t)(entry - bridge->Ports), "lifecycle")) {
            atomic_store(&entry->Queued, false);
        }
    }
    NetBridgeWakeWorker(bridge);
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
    uint64_t         revision;

    entry = __FindOrTakePort(bridge, device, port);
    if (entry == NULL) {
        NetBridgeIncrement(&bridge->Hook.LifecycleDropped);
        ERROR("NET-BRIDGE: no port entry left for device %u port %u", device, port);
        return;
    }

    // A running adapter is the only one that gets packets. Any other state,
    // and so every terminal one, stops admission at once. An instance whose
    // device was reported as removed stays refused, even if it reports that it
    // is running.
    if (status->State == NET_ADAPTER_RUNNING &&
        (entry->InstanceId != instance || !atomic_load(&entry->PublishedRemoved))) {
        entry->State = NET_BRIDGE_PORT_ACCEPTING;
    } else {
        entry->State = NET_BRIDGE_PORT_REFUSING;
    }

    if (!__PublishBegin(bridge, entry, &revision)) {
        return;
    }

    atomic_store_explicit(&entry->Device, device, memory_order_relaxed);
    atomic_store_explicit(&entry->Port, port, memory_order_relaxed);
    atomic_store_explicit(&entry->PublishedInstance, instance, memory_order_relaxed);
    atomic_store_explicit(&entry->PublishedState, (uint32_t)status->State, memory_order_relaxed);
    atomic_store_explicit(&entry->PublishedMtu, status->Mtu, memory_order_relaxed);
    atomic_store_explicit(&entry->PublishedTxSlots, status->TxSlots, memory_order_relaxed);
    atomic_store_explicit(&entry->PublishedMac, __PackMac(status->Mac), memory_order_relaxed);
    
    if (instance != entry->InstanceId) {
        atomic_store_explicit(&entry->PublishedRemoved, false, memory_order_relaxed);
        // The carrier of a new instance is not known until it reports one.
        atomic_store_explicit(&entry->PublishedCarrier, 0, memory_order_relaxed);
    }
    __PublishEnd(entry, revision);
    entry->InstanceId = instance;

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
    uint64_t         revision;

    // The state of an instance is always reported before its first link. A
    // report of any other instance than the current one belongs to a driver
    // that was replaced and must not change the carrier of its successor.
    entry = __FindPortInstance(bridge, device, port, instance);
    if (entry == NULL) {
        NetBridgeIncrement(&bridge->Hook.LifecycleDropped);
        return;
    }

    if (!__PublishBegin(bridge, entry, &revision)) {
        return;
    }

    atomic_store_explicit(
        &entry->PublishedCarrier,
        link->status == CTT_NETADAPTER_LINK_STATUS_UP ? 1 : 0,
        memory_order_relaxed
    );
    __PublishEnd(entry, revision);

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
    uint64_t         revision;

    // A removal of an instance that the port entry does not describe has
    // nothing to remove here.
    entry = __FindPortInstance(bridge, device, port, instance);
    if (entry == NULL) {
        return;
    }

    if (!__PublishBegin(bridge, entry, &revision)) {
        return;
    }

    entry->State = NET_BRIDGE_PORT_REFUSING;
    atomic_store_explicit(&entry->PublishedRemoved, true, memory_order_relaxed);
    atomic_store_explicit(&entry->RemovalRevision, revision, memory_order_relaxed);
    __PublishEnd(entry, revision);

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

    if (atomic_load(&entry->ReturnFailedInstance) == instance) {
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
    atomic_fetch_add(&bridge->Ports[portIndex].LiveRecords, 1);
}

void
NetBridgePortRemoveRxRecord(
    _In_ NetBridge_t* bridge,
    _In_ uint32_t     portIndex)
{
    atomic_fetch_sub(&bridge->Ports[portIndex].LiveRecords, 1);
}

void
NetBridgePortRefuseInstance(
    _In_ NetBridge_t* bridge,
    _In_ uint32_t     portIndex,
    _In_ uint64_t     instance)
{
    atomic_store(&bridge->Ports[portIndex].ReturnFailedInstance, instance);
}

bool
NetBridgeLifecycleHasWork(
    _In_ NetBridge_t* bridge)
{
    return NetRingGetCount(&bridge->Lifecycle) != 0;
}

// Copies the published values of a port entry. The copy is read again until
// the revision was even and the same before and after, which means no
// revision was being written while the values were read.
static void
__ReadPublished(
    _In_  NetBridgePort_t*           entry,
    _Out_ NetBridgeLifecycleEvent_t* lifecycleOut)
{
    uint64_t before;
    uint64_t after;
    uint64_t mac;

    do {
        before = atomic_load_explicit(&entry->Revision, memory_order_acquire);
        lifecycleOut->Device = atomic_load_explicit(&entry->Device, memory_order_relaxed);
        lifecycleOut->Port = atomic_load_explicit(&entry->Port, memory_order_relaxed);
        lifecycleOut->RemovalRevision = atomic_load_explicit(&entry->RemovalRevision, memory_order_relaxed);
        lifecycleOut->Removed = atomic_load_explicit(&entry->PublishedRemoved, memory_order_relaxed);
        lifecycleOut->InstanceId = atomic_load_explicit(&entry->PublishedInstance, memory_order_relaxed);
        lifecycleOut->State = (enum NetAdapterState)atomic_load_explicit(&entry->PublishedState, memory_order_relaxed);
        lifecycleOut->Mtu = atomic_load_explicit(&entry->PublishedMtu, memory_order_relaxed);
        lifecycleOut->TxSlots = atomic_load_explicit(&entry->PublishedTxSlots, memory_order_relaxed);
        mac = atomic_load_explicit(&entry->PublishedMac, memory_order_relaxed);
        lifecycleOut->CarrierUp = atomic_load_explicit(&entry->PublishedCarrier, memory_order_relaxed) != 0;
        atomic_thread_fence(memory_order_acquire);
        after = atomic_load_explicit(&entry->Revision, memory_order_relaxed);
    } while ((before & 1) != 0 || before != after);

    lifecycleOut->Revision = after;
    __UnpackMac(mac, lifecycleOut->Mac);
}

oserr_t
NetBridgeLifecycleNext(
    _In_  NetBridge_t*               bridge,
    _Out_ NetBridgeLifecycleEvent_t* lifecycleOut)
{
    NetBridgePort_t* entry;
    uint32_t         portIndex;

    if (!NetRingPop(&bridge->Lifecycle, &portIndex)) {
        return OS_ENOENT;
    }
    entry = &bridge->Ports[portIndex];

    // Clear the flag before reading. An update that lands while we read queues
    // the port entry again, so no update is lost.
    atomic_store(&entry->Queued, false);
    NET_TEST_HOOK(NetBridgeTestAfterDequeue);

    __ReadPublished(entry, lifecycleOut);
    NET_TEST_HOOK(NetBridgeTestAfterSnapshot);

    // A release that waits for an older revision is void now. If the new
    // state is terminal too, the worker asks again when it applies it.
    if (entry->Release.State == NET_BRIDGE_PORT_RELEASE_WAITING &&
        entry->Release.Revision != lifecycleOut->Revision) {
        entry->Release.State = NET_BRIDGE_PORT_RELEASE_NONE;
    }

    lifecycleOut->PortIndex = portIndex;
    return OS_EOK;
}

/**
 * Giving port entries back. All of it runs on the stack worker.
 */

// Tells if a port entry still shows the published state that a release
// names. A newer revision, or another instance, makes the release stale.
static bool
__IsPublishedState(
    _In_ NetBridgePort_t* entry,
    _In_ uint64_t         instance,
    _In_ uint64_t         revision)
{
    return atomic_load(&entry->PublishedInstance) == instance &&
           atomic_load(&entry->Revision) == revision;
}

// Tells if the release that waits on a port entry cannot go ahead yet. It
// waits while the stack has an interface for the device and port, so a later
// physical removal can still find the entry. It also waits while a received
// buffer of the instance is held, since the buffer must find its entry again.
static bool
__MustReleaseWait(
    _In_ NetBridge_t*     bridge,
    _In_ NetBridgePort_t* entry)
{
    NetInterfaceRef_t interfaceRef;
    oserr_t           oserr;

    // Only OS_ENOENT says that the interface is gone. Any other answer keeps
    // the entry.
    oserr = NetInterfaceTableFind(bridge->Interfaces, entry->Release.Device, entry->Release.Port, &interfaceRef);
    if (oserr != OS_ENOENT) {
        return true;
    }
    return atomic_load(&entry->LiveRecords) != 0;
}

// Gives a port entry back and ends the release that waited on it. The hook
// side compares the revision again before it frees the entry (see
// __FreeReleasedPorts). An update that races this store therefore prevents
// reuse even after the checks of the worker passed.
static void
__GiveBackPort(
    _In_ NetBridgePort_t* entry)
{
    atomic_store(&entry->ReleaseRevision, entry->Release.Revision);
    entry->Release.State = NET_BRIDGE_PORT_RELEASE_NONE;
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

    // The revision names one published state of the port entry, like a
    // generation names one use of a slot. Zero is never published.
    if (!NetSlotIsInRange(event->PortIndex, event->Revision, bridge->Config.MaxPorts) ||
        !NetBridgeIsTerminalState(event->State)) {
        return OS_EINVALPARAMS;
    }

    // A stale event is refused before anything is kept, so it cannot replace
    // a release that waits for the current revision.
    entry = &bridge->Ports[event->PortIndex];
    if (!__IsPublishedState(entry, event->InstanceId, event->Revision)) {
        return OS_ENOENT;
    }

    entry->Release = (NetBridgePortRelease_t) {
        .State = NET_BRIDGE_PORT_RELEASE_WAITING,
        .Device = event->Device,
        .Port = event->Port,
        .InstanceId = event->InstanceId,
        .Revision = event->Revision
    };
    if (__MustReleaseWait(bridge, entry)) {
        return OS_EBUSY;
    }
    __GiveBackPort(entry);
    return OS_EOK;
}

void
NetBridgeReleaseDrainedPorts(
    _In_ NetBridge_t* bridge)
{
    uint32_t i;

    for (i = 0; i < bridge->Config.MaxPorts; i++) {
        NetBridgePort_t* entry = &bridge->Ports[i];

        if (entry->Release.State != NET_BRIDGE_PORT_RELEASE_WAITING) {
            continue;
        }

        // A newer revision ends the release. It reaches the worker as its
        // own event.
        if (!__IsPublishedState(entry, entry->Release.InstanceId, entry->Release.Revision)) {
            entry->Release.State = NET_BRIDGE_PORT_RELEASE_NONE;
            continue;
        }
        if (__MustReleaseWait(bridge, entry)) {
            continue;
        }
        __GiveBackPort(entry);
    }
}
