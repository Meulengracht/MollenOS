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
 * Transmit records and the frames that are written into an adapter slot. A
 * sender begins a frame, which takes a record and an adapter slot, writes the
 * frame into the slot through the frame object (packet/frame.h), and commits
 * or aborts it. This file does those three steps, cancels an adapter slot,
 * frees a record again, and makes and splits the cookie that names a record.
 * It also keeps the counters of the records in use.
 *
 * No frame waits in the bridge. A sender that gets OS_EBUSY waits itself and
 * begins again later, so an adapter slot is only held while its frame is
 * written. One frame can be open at a time.
 *
 * Every function here runs on the stack worker, except NetBridgeTxSplitCookie,
 * which the hook side uses too.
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
    bridge->TxOpenRecord = NET_BRIDGE_TX_NO_RECORD;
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

/**
 * Admission and the records.
 */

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

// Checks that a frame can be sent on a binding now, and reads the interface
// for the steps that follow. The adapter may have been detached or replaced
// since the sender chose the binding.
//
// Returns OS_EOK, OS_ENOENT if the interface or the binding is gone, or
// OS_ENOTCONNECTED if the interface cannot send.
static oserr_t
__CheckBinding(
    _In_  NetBridge_t*           bridge,
    _In_  const NetBindingRef_t* binding,
    _Out_ NetInterface_t*        currentOut)
{
    oserr_t oserr;

    // An interface that was removed is the same to the sender as a binding
    // that was replaced, so both end with OS_ENOENT.
    oserr = NetInterfaceTableGet(bridge->Interfaces, &binding->Interface, currentOut);
    if (oserr != OS_EOK) {
        return OS_ENOENT;
    }

    if (!NetInterfaceHasBinding(currentOut, binding)) {
        return OS_ENOENT;
    }

    if (!NetInterfaceIsUsable(currentOut)) {
        return OS_ENOTCONNECTED;
    }
    return OS_EOK;
}

// Asks the adapter of an interface for a free slot, into the token of the
// record that the next frame will take. The record is still on the free list,
// so a refusal of the adapter costs no record and no generation. The adapter
// identity is stored first, because every later call for the record, and the
// check of its result, uses the stored values. Nothing reads them while the
// record is free.
static oserr_t
__AcquireAdapterSlot(
    _In_ NetBridge_t*          bridge,
    _In_ NetBridgeTxRecord_t*  record,
    _In_ const NetInterface_t* current)
{
    const NetBridgeBackend_t* backend = &bridge->Config.Backend;
    oserr_t                   oserr;

    atomic_store_explicit(&record->Device, current->Config.Device, memory_order_relaxed);
    atomic_store_explicit(&record->Port, current->Config.Port, memory_order_relaxed);
    atomic_store_explicit(&record->InstanceId, current->Binding.InstanceId, memory_order_relaxed);
    oserr = backend->TxAcquire(
        backend->Context,
        current->Config.Device,
        current->Config.Port,
        current->Binding.InstanceId,
        &record->Token
    );
    if (oserr != OS_EOK) {
        memset(&record->Token, 0, sizeof(record->Token));
    }
    return oserr;
}

// Takes the record at the top of the free list for a frame and starts a new
// use of it. The caller has checked that there is room (__HasRoom) and has
// filled in the token and the adapter identity of that record, so this cannot
// fail. Returns the index of the record.
static uint32_t
__TakeRecord(
    _In_ NetBridge_t*           bridge,
    _In_ const NetBindingRef_t* binding,
    _In_ enum NetPacketClass    packetClass)
{
    NetBridgeTxRecord_t* record;
    uint32_t             interfaceSlot = binding->Interface.Slot;
    uint32_t             recordIndex;
    uint32_t             generation;

    recordIndex = bridge->TxFree[--bridge->TxFreeCount];
    record = &bridge->Tx[recordIndex];
    generation = NetBridgeTxIdentityGetGeneration(atomic_load_explicit(&record->Identity, memory_order_relaxed)) + 1;

    record->State = NET_BRIDGE_TX_BUILDING;
    record->Binding = *binding;
    record->Class = packetClass;
    memset(&record->Completion, 0, sizeof(record->Completion));
    record->RetryAt = 0;
    atomic_store_explicit(
        &record->Identity,
        NetBridgeTxIdentityMake(generation, NET_BRIDGE_TX_PHASE_BUILDING),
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

void
NetBridgeTxFree(
    _In_ NetBridge_t* bridge,
    _In_ uint32_t     recordIndex)
{
    NetBridgeTxRecord_t* record = &bridge->Tx[recordIndex];
    uint32_t             interfaceSlot = record->Binding.Interface.Slot;

    memset(&record->Token, 0, sizeof(record->Token));
    memset(&record->Completion, 0, sizeof(record->Completion));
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

void
NetBridgeTxCancelAdapterSlot(
    _In_ NetBridge_t* bridge,
    _In_ uint32_t     recordIndex,
    _In_ uint64_t     retryAt)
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
        NetBridgeTxFree(bridge, recordIndex);
        return;
    }

    // The record keeps the token and stays reserved until a cancel works. The
    // first failure is logged, and every retry is counted.
    bridge->Worker.TxCancelFailures++;
    if (record->State != NET_BRIDGE_TX_CANCEL_PENDING) {
        ERROR("NET-BRIDGE: cancelling the adapter slot of transmit record %u failed: %u", recordIndex, oserr);
        record->State = NET_BRIDGE_TX_CANCEL_PENDING;
        bridge->TxCancelPending++;
    }
    record->RetryAt = retryAt;
}

/**
 * The frame that is being written.
 */

// Gives up the frame that is being written: its adapter slot is cancelled and
// its record is freed, or kept for another cancel if that fails. The bridge
// has no open frame afterwards. Nothing is reported to anyone.
static void
__AbortOpenFrame(
    _In_ NetBridge_t* bridge)
{
    uint32_t recordIndex = bridge->TxOpenRecord;

    bridge->TxOpenRecord = NET_BRIDGE_TX_NO_RECORD;
    bridge->Worker.TxAborted++;
    NetBridgeTxCancelAdapterSlot(bridge, recordIndex, NET_BRIDGE_RETRY_AT_ONCE);
}

// Finds the record of a frame and checks that it is the frame the bridge has
// open: the frame names a record and its current use, that record is being
// written, and it is the open one. A frame that was committed, aborted or
// given up by the bridge fails all of this.
static bool
__FindOpenFrame(
    _In_  NetBridge_t*      bridge,
    _In_  const NetFrame_t* frame,
    _Out_ uint32_t*         recordIndexOut)
{
    NetBridgeTxRecord_t* record;
    uint32_t             recordIndex;
    uint32_t             generation;
    uint64_t             identity;

    if (!NetFrameIsOpen(frame)) {
        return false;
    }

    NetBridgeTxSplitCookie(frame->Record, &generation, &recordIndex);
    if (recordIndex != bridge->TxOpenRecord || recordIndex >= bridge->Config.TxRecords) {
        return false;
    }

    record = &bridge->Tx[recordIndex];
    identity = atomic_load_explicit(&record->Identity, memory_order_relaxed);
    if (record->State != NET_BRIDGE_TX_BUILDING || NetBridgeTxIdentityGetGeneration(identity) != generation) {
        return false;
    }
    *recordIndexOut = recordIndex;
    return true;
}

oserr_t
NetBridgeTxBegin(
    _In_  NetBridge_t*           bridge,
    _In_  const NetBindingRef_t* binding,
    _In_  enum NetPacketClass    packetClass,
    _Out_ NetFrame_t*            frameOut)
{
    NetBridgeTxRecord_t* record;
    NetInterface_t       current;
    uint32_t             interfaceSlot;
    uint32_t             recordIndex;
    uint32_t             generation;
    uint32_t             limit;
    oserr_t              oserr;

    if (frameOut == NULL) {
        return OS_EINVALPARAMS;
    }
    memset(frameOut, 0, sizeof(*frameOut));

    if (binding == NULL) {
        return OS_EINVALPARAMS;
    }
    if (atomic_load(&bridge->State) != NET_BRIDGE_ADMITTING) {
        return OS_ENOTCONNECTED;
    }

    // The interface slot indexes the per-interface arrays of the bridge.
    interfaceSlot = binding->Interface.Slot;
    if (interfaceSlot >= NET_BRIDGE_MAX_INTERFACES) {
        return OS_EINVALPARAMS;
    }

    if (packetClass != NET_PACKET_CLASS_DATA && packetClass != NET_PACKET_CLASS_CONTROL) {
        return OS_EINVALPARAMS;
    }

    // A frame that is still open here was left behind by its sender, which
    // must commit or abort before it returns. Its adapter slot is given back
    // so that the slot is not lost.
    if (bridge->TxOpenRecord != NET_BRIDGE_TX_NO_RECORD) {
        ERROR("NET-BRIDGE: the frame of transmit record %u was neither committed nor aborted, aborting it",
              bridge->TxOpenRecord);
        bridge->Worker.TxBuildLeaks++;
        __AbortOpenFrame(bridge);
    }

    if (!__HasRoom(bridge, interfaceSlot, packetClass)) {
        return OS_EBUSY;
    }

    oserr = __CheckBinding(bridge, binding, &current);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // __HasRoom saw a free record. The adapter slot goes into that record
    // before it is taken, see __AcquireAdapterSlot.
    record = &bridge->Tx[bridge->TxFree[bridge->TxFreeCount - 1]];
    oserr = __AcquireAdapterSlot(bridge, record, &current);
    if (oserr != OS_EOK) {
        if (oserr == OS_EBUSY) {
            bridge->Worker.TxBusy++;
        }
        return oserr;
    }

    recordIndex = __TakeRecord(bridge, binding, packetClass);
    bridge->TxOpenRecord = recordIndex;

    // The frame may fill the slot, but not pass what the interface allows.
    // The MTU does not count the Ethernet header.
    limit = current.Config.Mtu + NET_ETHERNET_HEADER_SIZE;
    if (record->Token.Capacity < limit) {
        limit = record->Token.Capacity;
    }

    generation = NetBridgeTxIdentityGetGeneration(atomic_load_explicit(&record->Identity, memory_order_relaxed));
    oserr = NetFrameInit(frameOut, record->Token.Data, limit, NetBridgeTxMakeCookie(generation, recordIndex));
    if (oserr != OS_EOK) {
        // The adapter handed out a slot without memory or without room.
        ERROR("NET-BRIDGE: the adapter slot of transmit record %u cannot hold a frame (capacity %u): %u",
              recordIndex, record->Token.Capacity, oserr);
        __AbortOpenFrame(bridge);
        memset(frameOut, 0, sizeof(*frameOut));
        return oserr;
    }
    return OS_EOK;
}

// Hands the written frame of a record to the adapter. The SUBMITTING phase is
// published first, because the adapter identity of the record must be visible
// before the adapter can call back, and the hook may run before Submit returns.
// Returns the status of Submit.
static oserr_t
__SubmitFrame(
    _In_ NetBridge_t* bridge,
    _In_ uint32_t     recordIndex,
    _In_ uint32_t     length)
{
    const NetBridgeBackend_t* backend = &bridge->Config.Backend;
    NetBridgeTxRecord_t*      record = &bridge->Tx[recordIndex];
    uint64_t                  identity;
    uint64_t                  cookie;
    oserr_t                   oserr;

    identity = NetBridgeTxSetPhase(&record->Identity, NET_BRIDGE_TX_PHASE_SUBMITTING);
    cookie = NetBridgeTxMakeCookie(NetBridgeTxIdentityGetGeneration(identity), recordIndex);
    oserr = backend->TxSubmit(
        backend->Context,
        NetBridgeTxGetDevice(record),
        NetBridgeTxGetPort(record),
        NetBridgeTxGetInstance(record),
        &record->Token,
        length,
        cookie
    );
    if (oserr == OS_EOK) {
        // From here the adapter has the frame. Only its result is expected.
        NetBridgeTxSetPhase(&record->Identity, NET_BRIDGE_TX_PHASE_SUBMITTED);
        record->State = NET_BRIDGE_TX_SUBMITTED;
    }
    return oserr;
}

// Ends the open frame after its Submit failed. The change to FAILED and the
// result flag are one atomic step against the hook side. Either the hook sees
// FAILED and faults the bridge, or the result flag is seen here. A result for
// a frame whose submit failed is a broken promise of the adapter. Nobody can
// tell whether the adapter still uses the slot, so the bridge faults and
// keeps the record as it is. The registry stores the cookie only when Submit
// succeeds, so this does not happen with it.
static void
__EndFailedSubmit(
    _In_ NetBridge_t* bridge,
    _In_ uint32_t     recordIndex,
    _In_ oserr_t      submitStatus)
{
    NetBridgeTxRecord_t* record = &bridge->Tx[recordIndex];
    uint64_t             identity;

    identity = NetBridgeTxSetPhase(&record->Identity, NET_BRIDGE_TX_PHASE_FAILED);
    if ((identity & NET_BRIDGE_TX_IDENTITY_HAS_RESULT) != 0) {
        ERROR("NET-BRIDGE: transmit record %u got a result, but its submit failed: %u", recordIndex, submitStatus);
        bridge->TxOpenRecord = NET_BRIDGE_TX_NO_RECORD;
        NetBridgeFault(bridge, "transmit submit failed after its result arrived");
        return;
    }
    __AbortOpenFrame(bridge);
}

oserr_t
NetBridgeTxCommit(
    _In_    NetBridge_t*                   bridge,
    _InOut_ NetFrame_t*                    frame,
    _In_    const NetBridgeTxCompletion_t* completion)
{
    NetFrameChecksum_t   checksum;
    NetBridgeTxRecord_t* record;
    uint32_t             recordIndex;
    uint32_t             length;
    oserr_t              oserr;

    if (frame == NULL) {
        return OS_EINVALPARAMS;
    }
    if (!__FindOpenFrame(bridge, frame, &recordIndex)) {
        return OS_ENOENT;
    }
    record = &bridge->Tx[recordIndex];
    length = NetFrameGetLength(frame);
    checksum = *NetFrameGetChecksum(frame);

    // From here the frame ends in this call, whatever happens. The sender
    // never has to abort a frame it tried to commit, so its frame object is
    // closed now.
    memset(frame, 0, sizeof(*frame));

    if (completion == NULL || completion->Function == NULL || length < NET_ETHERNET_HEADER_SIZE) {
        __AbortOpenFrame(bridge);
        return OS_EINVALPARAMS;
    }

    // The hook side can fault the bridge at any time, also while a frame is
    // being written.
    if (atomic_load(&bridge->State) != NET_BRIDGE_ADMITTING) {
        __AbortOpenFrame(bridge);
        return OS_ENOTCONNECTED;
    }

    // The completion and the checksum request must be in place before Submit,
    // since the result may arrive before Submit returns.
    record->Completion = *completion;
    record->Token.Checksum = (NetAdapterTxChecksum_t) {
        .Start = checksum.Start,
        .Offset = checksum.Offset,
        .Udp = checksum.Udp
    };

    oserr = __SubmitFrame(bridge, recordIndex, length);
    if (oserr != OS_EOK) {
        __EndFailedSubmit(bridge, recordIndex, oserr);
        return oserr;
    }

    bridge->TxOpenRecord = NET_BRIDGE_TX_NO_RECORD;
    bridge->Worker.TxAccepted++;
    return OS_EOK;
}

oserr_t
NetBridgeTxAbort(
    _In_    NetBridge_t* bridge,
    _InOut_ NetFrame_t*  frame)
{
    uint32_t recordIndex;

    if (frame == NULL) {
        return OS_EINVALPARAMS;
    }
    if (!__FindOpenFrame(bridge, frame, &recordIndex)) {
        return OS_ENOENT;
    }

    memset(frame, 0, sizeof(*frame));
    __AbortOpenFrame(bridge);
    return OS_EOK;
}

/**
 * Sending a sealed frame.
 */

// Checks that a packet can be copied into an adapter slot: it must be sealed
// and must not be empty. A builder is refused here, while the packet is still
// with the caller. Returns OS_EOK with the length of the frame.
static oserr_t
__CheckSealedFrame(
    _In_  NetBridge_t*          bridge,
    _In_  const NetPacketRef_t* frame,
    _Out_ uint32_t*             lengthOut)
{
    bool    sealed;
    oserr_t oserr;

    // A stale reference is reported as such. Any other failure means the
    // reference is not one of this packet context.
    oserr = NetPacketIsSealed(bridge->Packets, frame, &sealed);
    if (oserr != OS_EOK) {
        return oserr == OS_ENOENT ? OS_ENOENT : OS_EINVALPARAMS;
    }

    oserr = NetPacketGetLength(bridge->Packets, frame, lengthOut);
    if (oserr != OS_EOK) {
        return oserr == OS_ENOENT ? OS_ENOENT : OS_EINVALPARAMS;
    }

    if (!sealed || *lengthOut == 0) {
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

oserr_t
NetBridgeTxEnqueue(
    _In_    NetBridge_t*                   bridge,
    _InOut_ NetPacketRef_t*                frame,
    _In_    const NetBindingRef_t*         binding,
    _In_    enum NetPacketClass            packetClass,
    _In_    const NetBridgeTxCompletion_t* completion)
{
    NetFrame_t slotFrame;
    uint32_t   length;
    oserr_t    oserr;

    if (frame == NULL || binding == NULL || completion == NULL || completion->Function == NULL) {
        return OS_EINVALPARAMS;
    }
    if (atomic_load(&bridge->State) != NET_BRIDGE_ADMITTING) {
        return OS_ENOTCONNECTED;
    }

    oserr = __CheckSealedFrame(bridge, frame, &length);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = NetBridgeTxBegin(bridge, binding, packetClass, &slotFrame);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // One copy, straight into the adapter slot. A frame that is larger than
    // the interface or the slot allows is refused by the limit of the frame.
    oserr = NetFrameAppendPacket(bridge->Packets, &slotFrame, frame, 0, length);
    if (oserr != OS_EOK) {
        if (oserr != OS_EBUFFER) {
            ERROR("NET-BRIDGE: copying a frame of %u bytes into its adapter slot failed: %u", length, oserr);
        }
        if (NetBridgeTxAbort(bridge, &slotFrame) != OS_EOK) {
            ERROR("NET-BRIDGE: the frame that could not be copied was not open any more");
        }
        return oserr;
    }

    // A commit that fails has ended the frame in the adapter slot itself. The
    // packet stays with the caller.
    oserr = NetBridgeTxCommit(bridge, &slotFrame, completion);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // The adapter has its own copy, so the packet is not needed any more. The
    // caller gave it up, so a failed release is only logged and the reference
    // is dropped.
    oserr = NetPacketRelease(bridge->Packets, frame);
    if (oserr != OS_EOK) {
        ERROR("NET-BRIDGE: releasing a frame that was handed to the adapter failed: %u", oserr);
    }
    *frame = NET_PACKET_REF_INVALID;
    return OS_EOK;
}
