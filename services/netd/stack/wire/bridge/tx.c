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
 */

#include "bridge-private.h"
#include <ddk/utils.h>
#include <string.h>

void
NetBridgeTxInit(
    _In_ NetBridge_t* bridge)
{
    uint32_t i;

    // The records are zero from their allocation, which is NET_BRIDGE_TX_FREE with
    // generation zero. The free list is a stack. It is filled in reverse, so the
    // records are handed out in rising order.
    for (i = 0; i < bridge->Config.TxRecords; i++) {
        bridge->TxFree[i] = bridge->Config.TxRecords - 1 - i;
    }
    bridge->TxFreeCount = bridge->Config.TxRecords;
    bridge->TxOpenRecord = NET_BRIDGE_TX_NO_RECORD;
    NetIndexListInit(&bridge->TxAdapterResults);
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

// Tells if an interface has a place left for a data frame of a sender. One place
// is kept for each of the other senders that has no data frame there. The sender
// itself needs no such place: if it has no frame yet, the place that was kept for
// it is still free.
static bool
__HasDataPlace(
    _In_ NetBridge_t*        bridge,
    _In_ uint32_t            interfaceSlot,
    _In_ enum NetFrameSender sender)
{
    const uint32_t* inUse = bridge->TxDataInUse[interfaceSlot];
    uint32_t        unavailable = 0;
    uint32_t        i;

    for (i = NET_FRAME_SENDER_NONE + 1; i < NET_FRAME_SENDER_END; i++) {
        unavailable += inUse[i];
        if (inUse[i] == 0 && i != (uint32_t)sender) {
            unavailable++;
        }
    }
    return unavailable < bridge->Config.TxPerInterface;
}

// Tells if a frame of the given class and sender may take a record. An interface
// can only hold its own share, so one that cannot send does not use up the
// records of the others. Data frames also leave the control reserve alone, and
// control frames only need a free record.
static bool
__HasRoom(
    _In_ NetBridge_t*        bridge,
    _In_ uint32_t            interfaceSlot,
    _In_ enum NetPacketClass packetClass,
    _In_ enum NetFrameSender sender)
{
    if (packetClass == NET_PACKET_CLASS_DATA) {
        return __HasDataPlace(bridge, interfaceSlot, sender) &&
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
// check of its result, uses the stored values. A late result of the last use is
// refused while the record is free, whatever these values are.
static oserr_t
__AcquireAdapterSlot(
    _In_ NetBridge_t*          bridge,
    _In_ NetBridgeTxRecord_t*  record,
    _In_ const NetInterface_t* current)
{
    const NetBridgeBackend_t* backend = &bridge->Config.Backend;
    oserr_t                   oserr;

    record->Device = current->Config.Device;
    record->Port = current->Config.Port;
    record->InstanceId = current->Binding.InstanceId;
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
    _In_ enum NetPacketClass    packetClass,
    _In_ enum NetFrameSender    sender)
{
    NetBridgeTxRecord_t* record;
    uint32_t             interfaceSlot = binding->Interface.Slot;
    uint32_t             recordIndex;

    recordIndex = bridge->TxFree[--bridge->TxFreeCount];
    record = &bridge->Tx[recordIndex];

    record->State = NET_BRIDGE_TX_BUILDING;
    record->Generation++;
    record->Binding = *binding;
    record->Class = packetClass;
    record->Sender = sender;
    memset(&record->Completion, 0, sizeof(record->Completion));
    record->RetryAt = 0;

    bridge->TxInUse++;
    if (packetClass == NET_PACKET_CLASS_DATA) {
        bridge->TxDataInUse[interfaceSlot][sender]++;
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

    bridge->TxInUse--;
    if (record->Class == NET_PACKET_CLASS_DATA) {
        bridge->TxDataInUse[interfaceSlot][record->Sender]--;
    } else {
        bridge->TxControlInUse[interfaceSlot]--;
    }

    // A wrapped generation could make an old cookie match a new transmit.
    // The record leaves service before that can happen. The cookie has 32 bits for
    // the generation, so its limit is checked here and not with the 64 bit helper
    // of util/slot.h.
    if (record->Generation == UINT32_MAX) {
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
        record->Device,
        record->Port,
        record->InstanceId,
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

    if (!NetFrameIsOpen(frame)) {
        return false;
    }

    NetBridgeTxSplitCookie(frame->Record, &generation, &recordIndex);
    if (recordIndex != bridge->TxOpenRecord || recordIndex >= bridge->Config.TxRecords) {
        return false;
    }

    record = &bridge->Tx[recordIndex];
    if (record->State != NET_BRIDGE_TX_BUILDING || record->Generation != generation) {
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
    _In_  enum NetFrameSender    sender,
    _Out_ NetFrame_t*            frameOut)
{
    NetBridgeTxRecord_t* record;
    NetInterface_t       current;
    uint32_t             interfaceSlot;
    uint32_t             recordIndex;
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

    // The sender indexes the counts of the data frames.
    if (packetClass == NET_PACKET_CLASS_DATA &&
        (sender == NET_FRAME_SENDER_NONE || (uint32_t)sender >= NET_FRAME_SENDER_END)) {
        ERROR("NET-BRIDGE: refusing a data frame that names no sender (%u)", (uint32_t)sender);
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

    if (!__HasRoom(bridge, interfaceSlot, packetClass, sender)) {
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

    recordIndex = __TakeRecord(bridge, binding, packetClass, sender);
    bridge->TxOpenRecord = recordIndex;

    // The frame may fill the slot, but not pass what the interface allows.
    // The MTU does not count the Ethernet header.
    limit = current.Config.Mtu + NET_ETHERNET_HEADER_SIZE;
    if (record->Token.Capacity < limit) {
        limit = record->Token.Capacity;
    }

    oserr = NetFrameInit(frameOut, record->Token.Data, limit, NetBridgeTxMakeCookie(record->Generation, recordIndex));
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

// Hands the written frame of a record to the adapter. Submit calls no hook, so the
// result cannot come before the record is SUBMITTED. Returns the status of Submit.
static oserr_t
__SubmitFrame(
    _In_ NetBridge_t* bridge,
    _In_ uint32_t     recordIndex,
    _In_ uint32_t     length)
{
    const NetBridgeBackend_t* backend = &bridge->Config.Backend;
    NetBridgeTxRecord_t*      record = &bridge->Tx[recordIndex];
    oserr_t                   oserr;

    oserr = backend->TxSubmit(
        backend->Context,
        record->Device,
        record->Port,
        record->InstanceId,
        &record->Token,
        length,
        NetBridgeTxMakeCookie(record->Generation, recordIndex)
    );
    if (oserr == OS_EOK) {
        // From here the adapter has the frame. Only its result is expected.
        record->State = NET_BRIDGE_TX_SUBMITTED;
    }
    return oserr;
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

    // The bridge may have been stopped or faulted since the frame was begun.
    if (atomic_load(&bridge->State) != NET_BRIDGE_ADMITTING) {
        __AbortOpenFrame(bridge);
        return OS_ENOTCONNECTED;
    }

    // The checksum request goes to the adapter with the token, so it must be in place
    // before Submit.
    record->Completion = *completion;
    record->Token.Checksum = (NetAdapterTxChecksum_t) {
        .Start = checksum.Start,
        .Offset = checksum.Offset,
        .Udp = checksum.Udp
    };

    oserr = __SubmitFrame(bridge, recordIndex, length);
    if (oserr != OS_EOK) {
        __AbortOpenFrame(bridge);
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
