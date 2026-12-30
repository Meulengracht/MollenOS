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
 * Receive part of the bridge: the hook that takes a received buffer into
 * a record, the worker functions that hand the record to the packet layer, and
 * the return of the buffer to the adapter.
 *
 * NetBridgeOfferRx is a hook and follows the rules of the hook side (see
 * bridge.h).
 *
 * A buffer goes back to the adapter in one of two ways. A buffer that was
 * dropped before it became a packet waits in a list of dropped buffers of the
 * bridge. A buffer that was imported is queued by the packet layer when the
 * last view of the packet is released (see packet/storage.h). Both are
 * returned by the return work source (see NetBridgeGetReturnSource), one
 * buffer per item.
 */

#include <os/syslog.h>
#include <string.h>

#include "bridge-private.h"
#include "../../base/packet/storage.h"

// Adds a record at the end of a receive list. The record must be in no other one, since
// the lists share their links.
static void
__AppendRecord(
    _In_ NetBridge_t*    bridge,
    _In_ NetIndexList_t* list,
    _In_ uint32_t        recordIndex)
{
    NetIndexListAppend(list, bridge->RxLinks, recordIndex);
}

// Takes the first record out of a receive list. Returns false if the list is empty.
static bool
__TakeFirstRecord(
    _In_  NetBridge_t*    bridge,
    _In_  NetIndexList_t* list,
    _Out_ uint32_t*       recordIndexOut)
{
    if (list->Head == NET_SLOT_NONE) {
        return false;
    }
    *recordIndexOut = list->Head;
    NetIndexListRemove(list, bridge->RxLinks, list->Head);
    return true;
}

void
NetBridgeRxInit(
    _In_ NetBridge_t* bridge)
{
    uint32_t i;

    NetIndexListInit(&bridge->RxReady);
    bridge->RxWaiting = 0;
    NetIndexListInit(&bridge->RxFree);
    NetIndexListInit(&bridge->RxDropped);
    NetIndexListInit(&bridge->RxDroppedRetry);
    for (i = 0; i < bridge->Config.RxRecords; i++) {
        __AppendRecord(bridge, &bridge->RxFree, i);
    }
}

bool
NetBridgeRxIsIdle(
    _In_ NetBridge_t* bridge)
{
    uint32_t i;

    for (i = 0; i < bridge->Config.RxRecords; i++) {
        if (bridge->Rx[i].State != NET_BRIDGE_RX_FREE) {
            return false;
        }
    }
    return true;
}

bool
NetBridgeOfferRx(
    _In_ void*                       context,
    _In_ uuid_t                      device,
    _In_ uint32_t                    port,
    _In_ uint64_t                    instance,
    _In_ const NetAdapterRxPacket_t* packet)
{
    NetBridge_t*         bridge = context;
    NetBridgeRxRecord_t* record;
    uint32_t             recordIndex;
    uint32_t             portIndex;
    oserr_t              oserr;

    bridge->Worker.RxOffered++;
    if (atomic_load(&bridge->State) != NET_BRIDGE_ADMITTING) {
        bridge->Worker.RxRefusedStopped++;
        return false;
    }

    // The offer must come from the running instance that the port entry
    // describes now.
    oserr = NetBridgePortAdmitRx(bridge, device, port, instance, &portIndex);
    if (oserr == OS_ENOENT) {
        bridge->Worker.RxRefusedNoPort++;
        return false;
    }
    if (oserr != OS_EOK) {
        bridge->Worker.RxRefusedStopped++;
        return false;
    }

    // Without a free record the token is not touched, so the adapter keeps it.
    if (!__TakeFirstRecord(bridge, &bridge->RxFree, &recordIndex)) {
        bridge->Worker.RxRefusedFull++;
        return false;
    }

    record = &bridge->Rx[recordIndex];
    record->Token = *packet;
    record->Device = device;
    record->Port = port;
    record->InstanceId = instance;
    record->PortIndex = portIndex;
    record->State = NET_BRIDGE_RX_READY;
    NetBridgePortAddRxRecord(bridge, portIndex);
    __AppendRecord(bridge, &bridge->RxReady, recordIndex);
    bridge->RxWaiting++;
    bridge->Worker.RxAccepted++;
    return true;
}

bool
NetBridgeRxHasWork(
    _In_ NetBridge_t* bridge)
{
    return bridge->RxReady.Head != NET_SLOT_NONE;
}

bool
NetBridgeRxHasRoom(
    _In_ NetBridge_t* bridge,
    _In_ uint32_t     count)
{
    // The list has one place for each receive record, and each frame that waits takes
    // one.
    return bridge->Config.RxRecords - bridge->RxWaiting >= count;
}

oserr_t
NetBridgeRxNext(
    _In_  NetBridge_t*   bridge,
    _Out_ NetBridgeRx_t* rxOut)
{
    NetBridgeRxRecord_t* record;
    uint32_t             recordIndex;

    if (!__TakeFirstRecord(bridge, &bridge->RxReady, &recordIndex)) {
        return OS_ENOENT;
    }
    bridge->RxWaiting--;

    // From here the caller owes the record one import or one drop.
    record = &bridge->Rx[recordIndex];
    record->State = NET_BRIDGE_RX_TAKEN;
    rxOut->Index = recordIndex;
    rxOut->Device = record->Device;
    rxOut->Port = record->Port;
    rxOut->InstanceId = record->InstanceId;
    rxOut->Data = record->Token.Data;
    rxOut->Length = record->Token.Length;
    rxOut->Checksum = record->Token.Checksum;
    return OS_EOK;
}

// Finds the record that NetBridgeRxNext handed out as rx, for the one import
// or drop that may follow.
//
// Returns NULL if the index names no record, or the record is not in the
// NET_BRIDGE_RX_TAKEN state. Such a record was imported or dropped before, or
// was never handed out. Handling it again would give its buffer to the adapter
// twice, so it is left alone. A caller that keeps to the rule of NetBridgeRx_t
// never gets here, so the bridge is faulted with the given reason.
static NetBridgeRxRecord_t*
__FindTakenRecord(
    _In_ NetBridge_t*         bridge,
    _In_ const NetBridgeRx_t* rx,
    _In_ const char*          faultReason)
{
    NetBridgeRxRecord_t* record;

    if (rx->Index >= bridge->Config.RxRecords) {
        ERROR("NET-BRIDGE: receive record %u does not exist, the bridge has %u",
              rx->Index, bridge->Config.RxRecords);
        NetBridgeFault(bridge, faultReason);
        return NULL;
    }

    record = &bridge->Rx[rx->Index];
    if (record->State != NET_BRIDGE_RX_TAKEN) {
        ERROR("NET-BRIDGE: receive record %u of device %u port %u is in state %u and waits for no import or drop",
              rx->Index, record->Device, record->Port, (uint32_t)record->State);
        NetBridgeFault(bridge, faultReason);
        return NULL;
    }
    return record;
}

oserr_t
NetBridgeRxImport(
    _In_  NetBridge_t*         bridge,
    _In_  const NetBridgeRx_t* rx,
    _Out_ NetPacketRef_t*      packetOut)
{
    NetBridgeRxRecord_t* record;
    oserr_t              oserr;

    record = __FindTakenRecord(bridge, rx, "import of a receive record that was not waiting for it");
    if (record == NULL) {
        return OS_EINVALPARAMS;
    }

    // The record index is the opaque key that brings the buffer back to us.
    // A failure is returned to the caller, which drops the record.
    oserr = NetPacketImport(bridge->Packets, rx->Data, rx->Length, rx->Index, packetOut);
    if (oserr != OS_EOK) {
        return oserr;
    }

    record->State = NET_BRIDGE_RX_IMPORTED;
    return OS_EOK;
}

void
NetBridgeRxDrop(
    _In_ NetBridge_t*         bridge,
    _In_ const NetBridgeRx_t* rx)
{
    NetBridgeRxRecord_t* record;

    record = __FindTakenRecord(bridge, rx, "drop of a receive record that was not waiting for it");
    if (record == NULL) {
        return;
    }

    record->State = NET_BRIDGE_RX_DROPPED;
    record->RetryAt = 0;
    __AppendRecord(bridge, &bridge->RxDropped, rx->Index);
}

// Puts a record whose buffer the adapter took back in the free list.
static void
__FreeRxRecord(
    _In_ NetBridge_t* bridge,
    _In_ uint32_t     recordIndex)
{
    NetBridgePortRemoveRxRecord(bridge, bridge->Rx[recordIndex].PortIndex);
    memset(&bridge->Rx[recordIndex], 0, sizeof(NetBridgeRxRecord_t));
    bridge->Worker.RxReturned++;
    __AppendRecord(bridge, &bridge->RxFree, recordIndex);
}

// Errors that the registry documents as temporary. Anything else, and OS_ENOENT
// in particular, means the token does not match what the adapter knows.
static bool
__IsTemporary(
    _In_ oserr_t status)
{
    return status == OS_EBUSY || status == OS_ETIMEOUT || status == OS_EINTERRUPTED;
}

// Handles a return that the adapter refused for good. The instance of the
// buffer gets no more packets admitted.
static void
__FailRxReturn(
    _In_ NetBridge_t* bridge,
    _In_ uint32_t     recordIndex,
    _In_ oserr_t      status)
{
    NetBridgeRxRecord_t* record = &bridge->Rx[recordIndex];

    // The record and its token are kept. The adapter may still use the buffer,
    // so it is neither reused nor treated as returned.
    record->State = NET_BRIDGE_RX_RETURN_FAILED;
    NetBridgePortRefuseInstance(bridge, record->PortIndex, record->InstanceId);
    bridge->Worker.RxReturnFailures++;
    ERROR("NET-BRIDGE: returning receive buffer %u of device %u port %u failed: %u, admission stopped",
          recordIndex, record->Device, record->Port, status);
}

// The retry time of the oldest dropped buffer whose return failed, or
// NET_TIME_NONE if there is none. The retry list is in the order of the retry
// times, because every retry waits the same delay from a clock that does not
// go back. Reading it changes nothing.
static uint64_t
__DroppedRetryTime(
    _In_ NetBridge_t* bridge)
{
    if (bridge->RxDroppedRetry.Head == NET_SLOT_NONE) {
        return NET_TIME_NONE;
    }
    return bridge->Rx[bridge->RxDroppedRetry.Head].RetryAt;
}

// Tells if a return to the adapter can run at time now, either a dropped
// packet or an imported buffer whose last view is gone.
static bool
__ReturnHasWork(
    _In_ void*    context,
    _In_ uint64_t now)
{
    NetBridge_t* bridge = context;
    uint64_t     deadline;

    if (bridge->RxDropped.Head != NET_SLOT_NONE || __DroppedRetryTime(bridge) <= now) {
        return true;
    }
    return NetStorageGetReturnDeadline(bridge->Packets, &deadline) == OS_EOK && deadline <= now;
}

// The earliest time a return of either kind can run. A dropped buffer that was
// never tried can run at once, which is time zero.
static uint64_t
__ReturnNextDeadline(
    _In_ void* context)
{
    NetBridge_t* bridge = context;
    uint64_t     deadline;
    uint64_t     storageDeadline;

    if (bridge->RxDropped.Head != NET_SLOT_NONE) {
        return 0;
    }

    deadline = __DroppedRetryTime(bridge);
    if (NetStorageGetReturnDeadline(bridge->Packets, &storageDeadline) == OS_EOK && storageDeadline < deadline) {
        deadline = storageDeadline;
    }
    return deadline;
}

// Takes the next dropped buffer that can be returned at time now. Buffers that
// were never tried come first, then the oldest retry if it is due.
static bool
__DroppedReturnTake(
    _In_  NetBridge_t* bridge,
    _In_  uint64_t     now,
    _Out_ uint32_t*    recordIndexOut)
{
    if (__TakeFirstRecord(bridge, &bridge->RxDropped, recordIndexOut)) {
        return true;
    }

    if (__DroppedRetryTime(bridge) > now) {
        return false;
    }
    return __TakeFirstRecord(bridge, &bridge->RxDroppedRetry, recordIndexOut);
}

// Gives the buffer of a record back to the adapter instance it came from.
static oserr_t
__ReleaseToAdapter(
    _In_ NetBridge_t* bridge,
    _In_ uint32_t     recordIndex)
{
    const NetBridgeBackend_t* backend = &bridge->Config.Backend;
    NetBridgeRxRecord_t*      record = &bridge->Rx[recordIndex];

    return backend->RxRelease(
        backend->Context,
        record->Device,
        record->Port,
        record->InstanceId,
        &record->Token
    );
}

// Returns the buffer of a dropped packet. It never became a packet, so there
// is no storage record to report to.
static void
__ReturnDropped(
    _In_ NetBridge_t* bridge,
    _In_ uint32_t     recordIndex,
    _In_ uint64_t     now)
{
    oserr_t oserr;

    oserr = __ReleaseToAdapter(bridge, recordIndex);
    if (oserr == OS_EOK) {
        __FreeRxRecord(bridge, recordIndex);
        return;
    }

    if (__IsTemporary(oserr)) {
        bridge->Rx[recordIndex].RetryAt = now + bridge->Config.RetryNanoseconds;
        bridge->Worker.RxReturnRetries++;
        __AppendRecord(bridge, &bridge->RxDroppedRetry, recordIndex);
        return;
    }
    __FailRxReturn(bridge, recordIndex, oserr);
}

// Returns the buffer of an imported packet whose last view is gone, and tells
// the packet layer how the return went, so its storage record follows the
// receive record.
static void
__ReturnImported(
    _In_ NetBridge_t*              bridge,
    _In_ const NetStorageReturn_t* ret,
    _In_ uint64_t                  now)
{
    uint32_t recordIndex = (uint32_t)ret->Key;
    oserr_t  releaseStatus;
    oserr_t  oserr;

    releaseStatus = __ReleaseToAdapter(bridge, recordIndex);
    if (releaseStatus == OS_EOK) {
        oserr = NetStorageCompleteReturn(bridge->Packets, ret);
        if (oserr != OS_EOK) {
            ERROR("NET-BRIDGE: completing the return of storage %u failed: %u", ret->Storage, oserr);
        }
        
        __FreeRxRecord(bridge, recordIndex);
        return;
    }

    if (__IsTemporary(releaseStatus)) {
        bridge->Worker.RxReturnRetries++;
        oserr = NetStorageRetryReturn(bridge->Packets, ret, now + bridge->Config.RetryNanoseconds);
        if (oserr != OS_EOK) {
            ERROR("NET-BRIDGE: scheduling the retry of storage %u failed: %u", ret->Storage, oserr);
        }
        return;
    }

    oserr = NetStorageFailReturn(bridge->Packets, ret);
    if (oserr != OS_EOK) {
        ERROR("NET-BRIDGE: faulting the storage %u failed: %u", ret->Storage, oserr);
    }
    __FailRxReturn(bridge, recordIndex, releaseStatus);
}

// Performs one return to the adapter. Success frees the record for new
// packets. A temporary error schedules a retry after the configured delay. Any
// other error keeps the record and stops admission for that adapter instance.
static void
__ReturnRunOne(
    _In_ void*    context,
    _In_ uint64_t now)
{
    NetBridge_t*       bridge = context;
    NetStorageReturn_t ret;
    uint32_t           recordIndex;

    // Dropped packets first. Their records are not known to the packet layer.
    if (__DroppedReturnTake(bridge, now, &recordIndex)) {
        __ReturnDropped(bridge, recordIndex, now);
        return;
    }

    // No return of the packet layer is due. That is the normal case.
    if (NetStorageNextReturn(bridge->Packets, now, &ret) != OS_EOK) {
        return;
    }
    __ReturnImported(bridge, &ret, now);
}

void
NetBridgeGetReturnSource(
    _In_  NetBridge_t*          bridge,
    _Out_ NetSchedulerSource_t* sourceOut)
{
    *sourceOut = (NetSchedulerSource_t) {
        .Context = bridge,
        .HasWork = __ReturnHasWork,
        .RunOne = __ReturnRunOne,
        .NextDeadline = __ReturnNextDeadline
    };
}
