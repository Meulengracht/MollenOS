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
 * What the whole bridge shares: creating and destroying it, the hook table for
 * the adapter registry, the fault path, waking the stack worker, stopping
 * admission, the idle check and the statistics.
 */

#include "bridge-private.h"
#include <ddk/utils.h>
#include <stdlib.h>

// The adapter code and the stack each define the size of an Ethernet header and
// of a hardware address, because neither includes the headers of the other.
// The bridge copies both between them, so the two definitions must agree.
_Static_assert(NET_ADAPTER_ETHERNET_HEADER_SIZE == NET_ETHERNET_HEADER_SIZE,
               "the adapter code and the stack must agree on the Ethernet header size");
_Static_assert(sizeof(((NetAdapterStatus_t*)0)->Mac) == NET_MAC_SIZE,
               "the adapter code and the stack must agree on the hardware address size");

// The lifecycle queue is a ring with one place per port entry, and a ring needs
// a capacity that is a power of two.
_Static_assert((NET_BRIDGE_MAX_PORTS & (NET_BRIDGE_MAX_PORTS - 1)) == 0,
               "NET_BRIDGE_MAX_PORTS must be a power of two");

static inline uint64_t
__Count(
    _In_ const atomic_uint_least64_t* counter)
{
    return atomic_load_explicit(counter, memory_order_relaxed);
}

void
NetBridgeWakeWorker(
    _In_ NetBridge_t* bridge)
{
    if (bridge->Config.Wake == NULL) {
        return;
    }

    // Published work stays published when the wake-up fails. The worker also
    // wakes up on a bounded timeout, so it is found even without the signal.
    // The failure is counted and not logged, because this runs in a hook
    // for every packet.
    if (bridge->Config.Wake(bridge->Config.WakeContext) != OS_EOK) {
        NetBridgeIncrement(&bridge->Hook.WakeFailures);
    }
}

void
NetBridgeFault(
    _In_ NetBridge_t* bridge,
    _In_ const char*  reason)
{
    // A fault is final and may replace any earlier state, so a plain store is
    // enough here.
    atomic_store(&bridge->State, NET_BRIDGE_FAULTED);
    NetGateClose(&bridge->RxGate);
    ERROR("NET-BRIDGE: adapter bridge fault: %s", reason);
}

bool
NetBridgePushRecord(
    _In_ NetBridge_t* bridge,
    _In_ NetRing_t*   queue,
    _In_ uint32_t     recordIndex,
    _In_ const char*  queueName)
{
    if (NetRingPush(queue, recordIndex)) {
        return true;
    }

    // The record cannot be published, and dropping it would lose track of it.
    // The bridge stops instead and keeps every record as it is.
    ERROR("NET-BRIDGE: the %s queue has no room for index %u", queueName, recordIndex);
    NetBridgeFault(bridge, "a record queue of the bridge is full");
    return false;
}

// Checks that the backend has every operation the bridge calls.
static bool
__IsValidBackend(
    _In_ const NetBridgeBackend_t* backend)
{
    if (backend->RxRelease == NULL) {
        ERROR("NET-BRIDGE: the backend has no RxRelease operation");
        return false;
    }

    if (backend->TxAcquire == NULL) {
        ERROR("NET-BRIDGE: the backend has no TxAcquire operation");
        return false;
    }

    if (backend->TxSubmit == NULL) {
        ERROR("NET-BRIDGE: the backend has no TxSubmit operation");
        return false;
    }

    if (backend->TxCancel == NULL) {
        ERROR("NET-BRIDGE: the backend has no TxCancel operation");
        return false;
    }
    return true;
}

// Checks the limits and the backend of a
// configuration. The rule that rejects a configuration is logged, so the
// caller of NetBridgeCreate can tell what to correct.
static bool
__IsValidConfig(
    _In_ const NetBridgeConfig_t* config)
{
    // Every record pool is the capacity of a ring.
    if (!IsPowerOfTwo(config->RxRecords)) {
        ERROR("NET-BRIDGE: %u receive records is not a power of two", config->RxRecords);
        return false;
    }

    if (!IsPowerOfTwo(config->TxRecords)) {
        ERROR("NET-BRIDGE: %u transmit records is not a power of two", config->TxRecords);
        return false;
    }

    if (config->MaxPorts == 0 || config->MaxPorts > NET_BRIDGE_MAX_PORTS) {
        ERROR("NET-BRIDGE: %u ports is outside the range 1 to %u", config->MaxPorts, NET_BRIDGE_MAX_PORTS);
        return false;
    }

    // The control reserve must leave records for data frames, and the share of
    // one interface must fit in what is left.
    if (config->TxControlReserve >= config->TxRecords) {
        ERROR("NET-BRIDGE: a control reserve of %u leaves none of the %u transmit records for data frames",
              config->TxControlReserve, config->TxRecords);
        return false;
    }

    if (config->TxPerInterface == 0 || config->TxPerInterface > config->TxRecords - config->TxControlReserve) {
        ERROR("NET-BRIDGE: %u transmit records per interface is outside the range 1 to %u",
              config->TxPerInterface, config->TxRecords - config->TxControlReserve);
        return false;
    }
    return __IsValidBackend(&config->Backend);
}

// Allocates the receive and transmit records, and the free list and the
// egress list links of the transmit records. On failure the caller frees what
// was allocated.
static oserr_t
__AllocateRecords(
    _In_ NetBridge_t*             bridge,
    _In_ const NetBridgeConfig_t* config)
{
    bridge->Rx = calloc(config->RxRecords, sizeof(NetBridgeRxRecord_t));
    if (bridge->Rx == NULL) {
        return OS_EOOM;
    }

    bridge->Tx = calloc(config->TxRecords, sizeof(NetBridgeTxRecord_t));
    if (bridge->Tx == NULL) {
        return OS_EOOM;
    }

    bridge->TxFree = calloc(config->TxRecords, sizeof(uint32_t));
    if (bridge->TxFree == NULL) {
        return OS_EOOM;
    }

    bridge->EgressLinks = calloc(config->TxRecords, sizeof(NetIndexLink_t));
    if (bridge->EgressLinks == NULL) {
        return OS_EOOM;
    }
    return OS_EOK;
}

// Allocates the queues. The lifecycle queue holds each port entry at most once,
// so room for every port entry means it cannot fill up. Each of the others must
// hold every record of its kind, so publishing a record never fails.
static oserr_t
__CreateQueues(
    _In_ NetBridge_t*             bridge,
    _In_ const NetBridgeConfig_t* config)
{
    oserr_t oserr;

    oserr = NetRingInit(&bridge->Lifecycle, NET_BRIDGE_MAX_PORTS);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = NetRingInit(&bridge->RxReady, config->RxRecords);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = NetRingInit(&bridge->RxFree, config->RxRecords);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = NetRingInit(&bridge->RxDropped, config->RxRecords);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = NetRingInit(&bridge->RxDroppedRetry, config->RxRecords);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = NetRingInit(&bridge->TxAdapterResults, config->TxRecords);
    if (oserr != OS_EOK) {
        return oserr;
    }
    return NetRingInit(&bridge->TxLocalResults, config->TxRecords);
}

// Frees the records, the queues and the bridge. Also used for a bridge that
// was only partly created. Its missing parts are still zero, which free and
// NetRingDestroy accept.
static void
__FreeBridge(
    _In_ NetBridge_t* bridge)
{
    free(bridge->Rx);
    free(bridge->Tx);
    free(bridge->TxFree);
    free(bridge->EgressLinks);
    NetRingDestroy(&bridge->Lifecycle);
    NetRingDestroy(&bridge->RxReady);
    NetRingDestroy(&bridge->RxFree);
    NetRingDestroy(&bridge->RxDropped);
    NetRingDestroy(&bridge->RxDroppedRetry);
    NetRingDestroy(&bridge->TxAdapterResults);
    NetRingDestroy(&bridge->TxLocalResults);
    free(bridge);
}

oserr_t
NetBridgeCreate(
    _In_  const NetBridgeConfig_t* config,
    _In_  NetPacketContext_t*      packets,
    _In_  NetInterfaceTable_t*     interfaces,
    _Out_ NetBridge_t**            bridgeOut)
{
    NetBridge_t* bridge;
    oserr_t      oserr;

    if (config == NULL || packets == NULL || interfaces == NULL || bridgeOut == NULL) {
        ERROR("NET-BRIDGE: creating a bridge needs a configuration, a packet context, "
              "an interface table and a pointer that receives the bridge");
        return OS_EINVALPARAMS;
    }

    if (!__IsValidConfig(config)) {
        return OS_EINVALPARAMS;
    }

    bridge = calloc(1, sizeof(NetBridge_t));
    if (bridge == NULL) {
        ERROR("NET-BRIDGE: failed to allocate the bridge");
        return OS_EOOM;
    }
    
    bridge->Config = *config;
    bridge->Packets = packets;
    bridge->Interfaces = interfaces;
    atomic_init(&bridge->State, NET_BRIDGE_ADMITTING);
    NetGateInit(&bridge->RxGate);

    oserr = __AllocateRecords(bridge, config);
    if (oserr != OS_EOK) {
        ERROR("NET-BRIDGE: failed to allocate the bridge records: %u", oserr);
        goto failed;
    }

    oserr = __CreateQueues(bridge, config);
    if (oserr != OS_EOK) {
        ERROR("NET-BRIDGE: failed to allocate the bridge queues: %u", oserr);
        goto failed;
    }

    // The records and queues exist. Each part now fills in its own, and none
    // of these steps can fail.
    NetBridgePortsInit(bridge);
    NetBridgeRxInit(bridge);
    NetBridgeTxInit(bridge);
    NetBridgeEgressInit(bridge);

    *bridgeOut = bridge;
    return OS_EOK;

failed:
    __FreeBridge(bridge);
    return oserr;
}

bool
NetBridgeIsIdle(
    _In_ NetBridge_t* bridge)
{
    NetPacketStats_t stats;

    // The gate is read before the queues. A hook publishes its record
    // before it leaves the gate (see util/gate.h), so the counts below include
    // the record of every hook that is no longer inside.
    if (!NetGateIsEmpty(&bridge->RxGate)) {
        return false;
    }

    NetPacketGetStats(bridge->Packets, &stats);
    return NetRingGetCount(&bridge->RxFree) == bridge->Config.RxRecords &&
           NetRingGetCount(&bridge->RxReady) == 0 &&
           NetRingGetCount(&bridge->RxDropped) == 0 &&
           NetRingGetCount(&bridge->RxDroppedRetry) == 0 &&
           bridge->TxInUse == 0 &&
           bridge->TxCancelPending == 0 &&
           stats.ExternalInUse == 0;
}

oserr_t
NetBridgeDestroy(
    _In_ NetBridge_t* bridge)
{
    if (!NetBridgeIsIdle(bridge)) {
        WARNING("NET-BRIDGE: refusing to destroy a bridge that still holds records");
        return OS_EBUSY;
    }

    __FreeBridge(bridge);
    return OS_EOK;
}

void
NetBridgeGetAdapterHooks(
    _In_  NetBridge_t*                   bridge,
    _Out_ NetworkAdapterRegistryHooks_t* hooksOut)
{
    // A frame that NetBridgeOfferRx declines is dropped by the adapter (see
    // bridge.h).
    *hooksOut = (NetworkAdapterRegistryHooks_t) {
        .Context = bridge,
        .ReceivePacket = NetBridgeOfferRx,
        .State = NetBridgeOnState,
        .Link = NetBridgeOnLink,
        .Removed = NetBridgeOnRemoved,
        .Transmitted = NetBridgeOnTransmitted
    };
}

bool
NetBridgeIsFaulted(
    _In_ NetBridge_t* bridge)
{
    return atomic_load(&bridge->State) == NET_BRIDGE_FAULTED;
}

void
NetBridgeStopAdmission(
    _In_ NetBridge_t* bridge)
{
    int expected = NET_BRIDGE_ADMITTING;

    // Only an admitting bridge becomes stopped. A bridge that is stopped
    // already stays so, and a faulted bridge must stay faulted. The exchange
    // does nothing in both cases, so its result is not needed. A plain store
    // could replace a fault that the hook side reports at the same time.
    (void)atomic_compare_exchange_strong(&bridge->State, &expected, NET_BRIDGE_STOPPED);
    NetGateClose(&bridge->RxGate);
}

void
NetBridgeGetStats(
    _In_  NetBridge_t*      bridge,
    _Out_ NetBridgeStats_t* statsOut)
{
    // The counters of the stack worker are plain values. The counters of the
    // hook side are atomics and are read one by one.
    *statsOut = bridge->Worker;
    statsOut->RxOffered = __Count(&bridge->Hook.RxOffered);
    statsOut->RxAccepted = __Count(&bridge->Hook.RxAccepted);
    statsOut->RxRefusedFull = __Count(&bridge->Hook.RxRefusedFull);
    statsOut->RxRefusedStopped = __Count(&bridge->Hook.RxRefusedStopped);
    statsOut->RxRefusedNoPort = __Count(&bridge->Hook.RxRefusedNoPort);
    statsOut->WakeFailures = __Count(&bridge->Hook.WakeFailures);
    statsOut->TxHooksStale = __Count(&bridge->Hook.TxHooksStale);
    statsOut->TxHooksDuplicate = __Count(&bridge->Hook.TxHooksDuplicate);
    statsOut->TxHooksUnexpected = __Count(&bridge->Hook.TxHooksUnexpected);
    statsOut->LifecycleDropped = __Count(&bridge->Hook.LifecycleDropped);
}
