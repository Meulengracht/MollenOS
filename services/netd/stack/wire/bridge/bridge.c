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
 * the adapter registry, the fault path, stopping admission, the idle check and the
 * statistics.
 */

#include "bridge-private.h"
#include <os/syslog.h>
#include <stdlib.h>

// The adapter code and the stack each define the size of an Ethernet header and
// of a hardware address, because neither includes the headers of the other.
// The bridge copies both between them, so the two definitions must agree.
_Static_assert(NET_ADAPTER_ETHERNET_HEADER_SIZE == NET_ETHERNET_HEADER_SIZE,
               "the adapter code and the stack must agree on the Ethernet header size");
_Static_assert(sizeof(((NetAdapterStatus_t*)0)->Mac) == NET_MAC_SIZE,
               "the adapter code and the stack must agree on the hardware address size");

void
NetBridgeFault(
    _In_ NetBridge_t* bridge,
    _In_ const char*  reason)
{
    // A fault is final and may replace any earlier state, so a plain store is
    // enough here.
    atomic_store(&bridge->State, NET_BRIDGE_FAULTED);
    ERROR("NET-BRIDGE: adapter bridge fault: %s", reason);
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

// Checks the limits and the backend of a configuration. The rule that rejects a
// configuration is logged, so the caller of NetBridgeCreate can tell what to
// correct.
static bool
__IsValidConfig(
    _In_ const NetBridgeConfig_t* config)
{
    if (config->RxRecords == 0) {
        ERROR("NET-BRIDGE: the bridge needs at least one receive record");
        return false;
    }

    if (config->MaxPorts == 0 || config->MaxPorts > NET_BRIDGE_MAX_PORTS) {
        ERROR("NET-BRIDGE: %u ports is outside the range 1 to %u", config->MaxPorts, NET_BRIDGE_MAX_PORTS);
        return false;
    }

    // The control reserve must leave records for data frames, and the share of
    // one interface must fit in what is left. This also refuses a bridge without
    // transmit records.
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

    // Every sender has a place kept for it on each interface.
    if (config->TxPerInterface < NET_FRAME_SENDER_COUNT) {
        ERROR("NET-BRIDGE: %u transmit records per interface leaves no place for each of the %u senders",
              config->TxPerInterface, NET_FRAME_SENDER_COUNT);
        return false;
    }
    return __IsValidBackend(&config->Backend);
}

// Allocates the receive records with their links, and the transmit records with their
// free list and their links. On failure the caller frees what was allocated.
static oserr_t
__AllocateRecords(
    _In_ NetBridge_t*             bridge,
    _In_ const NetBridgeConfig_t* config)
{
    bridge->Rx = calloc(config->RxRecords, sizeof(NetBridgeRxRecord_t));
    if (bridge->Rx == NULL) {
        return OS_EOOM;
    }

    bridge->RxLinks = calloc(config->RxRecords, sizeof(NetIndexLink_t));
    if (bridge->RxLinks == NULL) {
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

    bridge->TxLinks = calloc(config->TxRecords, sizeof(NetIndexLink_t));
    if (bridge->TxLinks == NULL) {
        return OS_EOOM;
    }
    return OS_EOK;
}

// Frees the records, their links and the bridge. Also used for a bridge that
// was only partly created. Its missing parts are still NULL, which free accepts.
static void
__FreeBridge(
    _In_ NetBridge_t* bridge)
{
    free(bridge->Rx);
    free(bridge->RxLinks);
    free(bridge->Tx);
    free(bridge->TxFree);
    free(bridge->TxLinks);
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

    oserr = __AllocateRecords(bridge, config);
    if (oserr != OS_EOK) {
        ERROR("NET-BRIDGE: failed to allocate the bridge records: %u", oserr);
        goto failed;
    }

    // The records exist. Each part now fills in its own, and none of these steps can
    // fail.
    NetBridgePortsInit(bridge);
    NetBridgeRxInit(bridge);
    NetBridgeTxInit(bridge);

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

    NetPacketGetStats(bridge->Packets, &stats);
    return NetBridgeRxIsIdle(bridge) &&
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
    // does nothing in both cases, so its result is not needed.
    (void)atomic_compare_exchange_strong(&bridge->State, &expected, NET_BRIDGE_STOPPED);
}

void
NetBridgeGetStats(
    _In_  NetBridge_t*      bridge,
    _Out_ NetBridgeStats_t* statsOut)
{
    *statsOut = bridge->Worker;
}
