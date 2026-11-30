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
 * Transmit records and the admission of frames. This file takes a record for
 * a frame, moves it through the submit, ends it without the adapter, cancels
 * its adapter slot, frees it again, and makes and splits the cookie that names
 * it. It also keeps the counters of the records in use. Every function here
 * runs on the stack worker, except NetBridgeTxSplitCookie, which the hook side
 * uses too.
 */

#include "bridge-private.h"
#include <ddk/utils.h>
#include <string.h>

void
NetBridgeTxInit(
    _In_ NetBridge_t* bridge)
{
    uint32_t i;

    // The free list is a stack. It is filled in reverse, so the records are
    // handed out in rising order.
    for (i = 0; i < bridge->Config.TxRecords; i++) {
        atomic_init(&bridge->Tx[i].Identity, NetBridgeTxIdentityMake(0, NET_BRIDGE_TX_PHASE_IDLE));
        atomic_init(&bridge->Tx[i].Device, 0);
        atomic_init(&bridge->Tx[i].Port, 0);
        atomic_init(&bridge->Tx[i].InstanceId, 0);
        atomic_init(&bridge->Tx[i].AdapterStatus, 0);
        bridge->TxFree[i] = bridge->Config.TxRecords - 1 - i;
    }
    bridge->TxFreeCount = bridge->Config.TxRecords;
}

uint64_t
NetBridgeTxMakeCookie(
    _In_ uint32_t generation,
    _In_ uint32_t recordIndex)
{
    return ((uint64_t)generation << 32) | recordIndex;
}

void
NetBridgeTxSplitCookie(
    _In_  uint64_t  cookie,
    _Out_ uint32_t* generationOut,
    _Out_ uint32_t* recordIndexOut)
{
    *generationOut = (uint32_t)(cookie >> 32);
    *recordIndexOut = (uint32_t)cookie;
}

// Checks that a frame can be copied to an adapter later: it must be sealed and
// must not be empty. A builder is refused here, while the packet is still with
// the caller.
static oserr_t
__CheckSealedFrame(
    _In_ NetBridge_t*          bridge,
    _In_ const NetPacketRef_t* frame)
{
    uint32_t length;
    bool     sealed;
    oserr_t  oserr;

    // A stale reference is reported as such. Any other failure means the
    // reference is not one of this packet context.
    oserr = NetPacketIsSealed(bridge->Packets, frame, &sealed);
    if (oserr != OS_EOK) {
        return oserr == OS_ENOENT ? OS_ENOENT : OS_EINVALPARAMS;
    }

    oserr = NetPacketGetLength(bridge->Packets, frame, &length);
    if (oserr != OS_EOK) {
        return oserr == OS_ENOENT ? OS_ENOENT : OS_EINVALPARAMS;
    }

    if (!sealed || length == 0) {
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

// Tells if a frame of the given class may take a record. An interface can only
// hold its own share, so one that cannot send does not use up the records of
// the others. Data frames also leave the control reserve alone, and control
// frames only need a free record.
static bool
__HasRoom(
    _In_ NetBridge_t*        bridge,
    _In_ uint32_t            interfaceSlot,
    _In_ enum NetPacketClass packetClass)
{
    if (packetClass == NET_PACKET_CLASS_DATA) {
        return bridge->TxDataInUse[interfaceSlot] < bridge->Config.TxPerInterface &&
               bridge->TxFreeCount > bridge->Config.TxControlReserve;
    }
    return bridge->TxControlInUse[interfaceSlot] < bridge->Config.TxControlReserve &&
           bridge->TxFreeCount != 0;
}

// Takes a free record for a frame and starts a new use of it. The caller has
// checked that there is room (__HasRoom), so this cannot fail. The frame now
// belongs to the record. Returns the index of the record.
static uint32_t
__TakeRecord(
    _In_ NetBridge_t*                   bridge,
    _In_ const NetPacketRef_t*          frame,
    _In_ const NetBindingRef_t*         binding,
    _In_ enum NetPacketClass            packetClass,
    _In_ const NetBridgeTxCompletion_t* completion)
{
    NetBridgeTxRecord_t* record;
    uint32_t             interfaceSlot = binding->Interface.Slot;
    uint32_t             recordIndex;
    uint32_t             generation;

    recordIndex = bridge->TxFree[--bridge->TxFreeCount];
    record = &bridge->Tx[recordIndex];
    generation = NetBridgeTxIdentityGetGeneration(atomic_load_explicit(&record->Identity, memory_order_relaxed)) + 1;

    record->State = NET_BRIDGE_TX_QUEUED;
    record->Frame = *frame;
    record->Binding = *binding;
    record->Class = packetClass;
    record->Completion = *completion;
    record->LocalStatus = OS_EOK;
    atomic_store_explicit(
        &record->Identity,
        NetBridgeTxIdentityMake(generation, NET_BRIDGE_TX_PHASE_QUEUED),
        memory_order_release
    );

    bridge->TxInUse++;
    if (packetClass == NET_PACKET_CLASS_DATA) {
        bridge->TxDataInUse[interfaceSlot]++;
    } else {
        bridge->TxControlInUse[interfaceSlot]++;
    }
    return recordIndex;
}

oserr_t
NetBridgeTxEnqueue(
    _In_    NetBridge_t*                   bridge,
    _InOut_ NetPacketRef_t*                frame,
    _In_    const NetBindingRef_t*         binding,
    _In_    enum NetPacketClass            packetClass,
    _In_    const NetBridgeTxCompletion_t* completion)
{
    uint32_t interfaceSlot;
    uint32_t recordIndex;
    oserr_t  oserr;

    if (frame == NULL || binding == NULL || completion == NULL || completion->Function == NULL) {
        return OS_EINVALPARAMS;
    }
    if (atomic_load(&bridge->State) != NET_BRIDGE_ADMITTING) {
        return OS_ENOTCONNECTED;
    }

    oserr = __CheckSealedFrame(bridge, frame);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // The interface slot indexes the per-interface arrays of the bridge.
    interfaceSlot = binding->Interface.Slot;
    if (interfaceSlot >= NET_BRIDGE_MAX_INTERFACES) {
        return OS_EINVALPARAMS;
    }

    if (packetClass != NET_PACKET_CLASS_DATA && packetClass != NET_PACKET_CLASS_CONTROL) {
        return OS_EINVALPARAMS;
    }

    if (!__HasRoom(bridge, interfaceSlot, packetClass)) {
        return OS_EBUSY;
    }

    recordIndex = __TakeRecord(bridge, frame, binding, packetClass, completion);
    bridge->Worker.TxAccepted++;
    NetBridgeEgressAppend(bridge, interfaceSlot, recordIndex);

    *frame = NET_PACKET_REF_INVALID;
    return OS_EOK;
}

// Releases the frame of a record, if it still has one. The record ends either
// way, so a failure is only logged and the reference is dropped.
static void
__ReleaseFrame(
    _In_ NetBridge_t* bridge,
    _In_ uint32_t     recordIndex)
{
    NetBridgeTxRecord_t* record = &bridge->Tx[recordIndex];
    oserr_t              oserr;

    if (!NetPacketRefIsValid(&record->Frame)) {
        return;
    }

    oserr = NetPacketRelease(bridge->Packets, &record->Frame);
    if (oserr != OS_EOK) {
        ERROR("NET-BRIDGE: releasing the frame of transmit record %u failed: %u", recordIndex, oserr);
    }
    record->Frame = NET_PACKET_REF_INVALID;
}

void
NetBridgeTxFinishLocal(
    _In_ NetBridge_t* bridge,
    _In_ uint32_t     recordIndex,
    _In_ oserr_t      status)
{
    NetBridgeTxRecord_t* record = &bridge->Tx[recordIndex];

    __ReleaseFrame(bridge, recordIndex);
    record->LocalStatus = status;
    record->State = NET_BRIDGE_TX_DONE;
    NetBridgePushRecord(bridge, &bridge->TxLocalResults, recordIndex, "local result");
}

void
NetBridgeTxCancelAdapterSlot(
    _In_ NetBridge_t* bridge,
    _In_ uint32_t     recordIndex,
    _In_ oserr_t      status,
    _In_ uint64_t     now)
{
    const NetBridgeBackend_t* backend = &bridge->Config.Backend;
    NetBridgeTxRecord_t*      record = &bridge->Tx[recordIndex];
    oserr_t                   oserr;

    oserr = backend->TxCancel(
        backend->Context,
        NetBridgeTxGetDevice(record),
        NetBridgeTxGetPort(record),
        NetBridgeTxGetInstance(record),
        &record->Token
    );
    if (oserr == OS_EOK) {
        if (record->State == NET_BRIDGE_TX_CANCEL_PENDING) {
            bridge->TxCancelPending--;
        }
        NetBridgeTxFinishLocal(bridge, recordIndex, status);
        return;
    }

    // The record keeps the token and stays reserved until a cancel works. The
    // first failure is logged, and every retry is counted.
    bridge->Worker.TxCancelFailures++;
    if (record->State != NET_BRIDGE_TX_CANCEL_PENDING) {
        ERROR("NET-BRIDGE: cancelling the adapter slot of transmit record %u failed: %u", recordIndex, oserr);
        __ReleaseFrame(bridge, recordIndex);
        record->LocalStatus = status;
        record->State = NET_BRIDGE_TX_CANCEL_PENDING;
        bridge->TxCancelPending++;
    }
    record->RetryAt = now + bridge->Config.RetryNanoseconds;
}

uint64_t
NetBridgeTxBeginSubmit(
    _In_ NetBridge_t* bridge,
    _In_ uint32_t     recordIndex)
{
    NetBridgeTxRecord_t* record = &bridge->Tx[recordIndex];
    uint64_t             identity;

    // The adapter identity of the record must be visible before the adapter
    // can call back, and the hook may run before Submit returns.
    identity = NetBridgeTxSetPhase(&record->Identity, NET_BRIDGE_TX_PHASE_SUBMITTING);
    return NetBridgeTxMakeCookie(NetBridgeTxIdentityGetGeneration(identity), recordIndex);
}

void
NetBridgeTxEndSubmit(
    _In_ NetBridge_t* bridge,
    _In_ uint32_t     recordIndex,
    _In_ oserr_t      submitStatus,
    _In_ uint64_t     now)
{
    NetBridgeTxRecord_t* record = &bridge->Tx[recordIndex];
    uint64_t             identity;

    if (submitStatus == OS_EOK) {
        // From here the adapter has the frame. Only its result is expected.
        NetBridgeTxSetPhase(&record->Identity, NET_BRIDGE_TX_PHASE_SUBMITTED);
        record->State = NET_BRIDGE_TX_SUBMITTED;
        __ReleaseFrame(bridge, recordIndex);
        return;
    }

    // The change to FAILED and the result flag are one atomic step against the
    // hook side. Either the hook sees FAILED and faults the bridge, or the
    // result flag is seen here. A result for a frame whose submit failed is a
    // broken promise of the adapter. Nobody can tell whether the adapter still
    // uses the slot, so the bridge faults and keeps the record as it is. The
    // registry stores the cookie only when Submit succeeds, so this does not
    // happen with it.
    identity = NetBridgeTxSetPhase(&record->Identity, NET_BRIDGE_TX_PHASE_FAILED);
    if ((identity & NET_BRIDGE_TX_IDENTITY_HAS_RESULT) != 0) {
        ERROR("NET-BRIDGE: transmit record %u got a result, but its submit failed: %u", recordIndex, submitStatus);
        NetBridgeFault(bridge, "transmit submit failed after its result arrived");
        return;
    }
    NetBridgeTxCancelAdapterSlot(bridge, recordIndex, submitStatus, now);
}

void
NetBridgeTxFree(
    _In_ NetBridge_t* bridge,
    _In_ uint32_t     recordIndex)
{
    NetBridgeTxRecord_t* record = &bridge->Tx[recordIndex];
    uint32_t             interfaceSlot = record->Binding.Interface.Slot;

    memset(&record->Frame, 0, sizeof(record->Frame));
    memset(&record->Token, 0, sizeof(record->Token));
    NetBridgeTxSetPhase(&record->Identity, NET_BRIDGE_TX_PHASE_IDLE);

    bridge->TxInUse--;
    if (record->Class == NET_PACKET_CLASS_DATA) {
        bridge->TxDataInUse[interfaceSlot]--;
    } else {
        bridge->TxControlInUse[interfaceSlot]--;
    }

    // A wrapped generation could make an old cookie match a new transmit.
    // The record leaves service before that can happen. The generation is the
    // 32 bit part of the identity, so its limit is checked here and not with
    // the 64 bit helper of util/slot.h.
    if (NetBridgeTxIdentityGetGeneration(atomic_load_explicit(&record->Identity, memory_order_relaxed)) == UINT32_MAX) {
        record->State = NET_BRIDGE_TX_RETIRED;
        WARNING("NET-BRIDGE: transmit record %u ran out of generations and is retired", recordIndex);
        return;
    }
    record->State = NET_BRIDGE_TX_FREE;
    bridge->TxFree[bridge->TxFreeCount++] = recordIndex;
}
