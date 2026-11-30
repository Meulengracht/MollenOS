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
 * Frames that wait for an adapter, and handing them to it.
 *
 * Frames that were accepted for transmission wait in lists, one per interface
 * and packet class. This file keeps those lists and makes the two choices that
 * decide the order: which interface is served next, and which packet class of
 * that interface. Interfaces take turns, so one that cannot send does not hold
 * the others back. Control and data frames of one interface alternate when
 * both are waiting. The chosen frame is checked against its binding, copied
 * into an adapter slot and submitted. A frame that cannot be sent ends with
 * its error (NetBridgeTxFinishLocal).
 *
 * Every function here runs on the stack worker.
 */

#include "bridge-private.h"
#include <ddk/utils.h>

void
NetBridgeEgressInit(
    _In_ NetBridge_t* bridge)
{
    uint32_t i;

    for (i = 0; i < NET_BRIDGE_MAX_INTERFACES; i++) {
        NetIndexListInit(&bridge->Egress[i][NET_PACKET_CLASS_DATA]);
        NetIndexListInit(&bridge->Egress[i][NET_PACKET_CLASS_CONTROL]);
    }
}

/**
 * The lists and the choice of the next frame.
 */

// Tells if an interface has a frame of any class waiting.
static bool
__HasFrame(
    _In_ NetBridge_t* bridge,
    _In_ uint32_t     interfaceSlot)
{
    return !NetIndexListIsEmpty(&bridge->Egress[interfaceSlot][NET_PACKET_CLASS_DATA]) ||
           !NetIndexListIsEmpty(&bridge->Egress[interfaceSlot][NET_PACKET_CLASS_CONTROL]);
}

// Adds a record to the end of the list of its interface and packet class.
void
NetBridgeEgressAppend(
    _In_ NetBridge_t* bridge,
    _In_ uint32_t     interfaceSlot,
    _In_ uint32_t     recordIndex)
{
    enum NetPacketClass packetClass = bridge->Tx[recordIndex].Class;

    NetIndexListAppend(&bridge->Egress[interfaceSlot][packetClass], bridge->EgressLinks, recordIndex);
}

// Takes the oldest frame of one packet class out of its interface list. The
// list must not be empty. Returns the index of the transmit record.
static uint32_t
__RemoveHead(
    _In_ NetBridge_t*        bridge,
    _In_ uint32_t            interfaceSlot,
    _In_ enum NetPacketClass packetClass)
{
    uint32_t recordIndex = bridge->Egress[interfaceSlot][packetClass].Head;

    NetIndexListRemove(&bridge->Egress[interfaceSlot][packetClass], bridge->EgressLinks, recordIndex);
    bridge->EgressLastControl[interfaceSlot] = packetClass == NET_PACKET_CLASS_CONTROL;
    return recordIndex;
}

// Picks the interface whose frame runs next: the first one after the previous
// pick that has a frame and whose adapter is not in its busy wait. Returns
// true with the interface slot, or false if no frame can run.
static bool
__SelectInterface(
    _In_  NetBridge_t* bridge,
    _In_  uint64_t     now,
    _Out_ uint32_t*    interfaceSlotOut)
{
    uint32_t i;

    for (i = 0; i < NET_BRIDGE_MAX_INTERFACES; i++) {
        uint32_t interfaceSlot = (bridge->EgressNextInterfaceSlot + i) % NET_BRIDGE_MAX_INTERFACES;

        if (__HasFrame(bridge, interfaceSlot) && now >= bridge->EgressBusyUntil[interfaceSlot]) {
            *interfaceSlotOut = interfaceSlot;
            return true;
        }
    }
    return false;
}

// Picks the packet class that runs next on an interface that has a frame.
// Control and data alternate when both are ready. This bounds the delay of an
// ACK without allowing a control flood to starve queued data.
static enum NetPacketClass
__PickClass(
    _In_ NetBridge_t* bridge,
    _In_ uint32_t     interfaceSlot)
{
    bool hasControl = !NetIndexListIsEmpty(&bridge->Egress[interfaceSlot][NET_PACKET_CLASS_CONTROL]);
    bool hasData = !NetIndexListIsEmpty(&bridge->Egress[interfaceSlot][NET_PACKET_CLASS_DATA]);

    if (hasControl && (!bridge->EgressLastControl[interfaceSlot] || !hasData)) {
        return NET_PACKET_CLASS_CONTROL;
    }
    return NET_PACKET_CLASS_DATA;
}

// Tells if the frame of some interface can be handled at time now. It cannot
// while the adapter of the interface reported no free adapter slot, until the
// retry time or until a transmit result has freed one.
static bool
__EgressHasWork(
    _In_ void*    context,
    _In_ uint64_t now)
{
    NetBridge_t* bridge = context;
    uint32_t     interfaceSlot;

    return __SelectInterface(bridge, now, &interfaceSlot);
}

// The earliest retry time of an interface whose adapter was busy.
static uint64_t
__EgressNextDeadline(
    _In_ void* context)
{
    NetBridge_t* bridge = context;
    uint64_t     deadline = NET_TIME_NONE;
    uint32_t     interfaceSlot;

    for (interfaceSlot = 0; interfaceSlot < NET_BRIDGE_MAX_INTERFACES; interfaceSlot++) {
        if (__HasFrame(bridge, interfaceSlot) && bridge->EgressBusyUntil[interfaceSlot] != 0 &&
            bridge->EgressBusyUntil[interfaceSlot] < deadline) {
            deadline = bridge->EgressBusyUntil[interfaceSlot];
        }
    }
    return deadline;
}

/**
 * Handing the chosen frame to the adapter.
 */

// Checks that a queued frame can still be sent, and reads the interface and
// the frame length for the steps that follow. The binding is checked again
// here. The adapter may have been detached or replaced while the frame was
// queued, and the frame was prepared for the old one only.
//
// Returns OS_EOK, or the status the frame ends with: OS_ENOENT if the binding
// is gone, OS_ENOTCONNECTED if the interface cannot send, OS_EBUFFER if the
// frame is larger than the interface allows, or the error of reading the
// length.
static oserr_t
__EgressCheckFrame(
    _In_  NetBridge_t*    bridge,
    _In_  uint32_t        recordIndex,
    _Out_ NetInterface_t* currentOut,
    _Out_ uint32_t*       lengthOut)
{
    NetBridgeTxRecord_t* record = &bridge->Tx[recordIndex];
    oserr_t              oserr;

    // An interface that was removed is the same to the frame as a binding
    // that was replaced, so both end with OS_ENOENT.
    oserr = NetInterfaceTableGet(bridge->Interfaces, &record->Binding.Interface, currentOut);
    if (oserr != OS_EOK) {
        return OS_ENOENT;
    }

    if (!NetInterfaceHasBinding(currentOut, &record->Binding)) {
        return OS_ENOENT;
    }

    if (!NetInterfaceIsUsable(currentOut)) {
        return OS_ENOTCONNECTED;
    }

    oserr = NetPacketGetLength(bridge->Packets, &record->Frame, lengthOut);
    if (oserr != OS_EOK) {
        ERROR("NET-BRIDGE: reading the length of transmit record %u failed: %u", recordIndex, oserr);
        return oserr;
    }
    // The effective MTU does not count the Ethernet header.
    if (*lengthOut > currentOut->Config.Mtu + NET_ETHERNET_HEADER_SIZE) {
        return OS_EBUFFER;
    }
    return OS_EOK;
}

// Stores the adapter identity in the record and asks that adapter for a free
// slot. The identity is stored first, because every later call for the record,
// and the check of its result, uses the stored values.
static oserr_t
__EgressAcquire(
    _In_ NetBridge_t*          bridge,
    _In_ NetBridgeTxRecord_t*  record,
    _In_ const NetInterface_t* current)
{
    const NetBridgeBackend_t* backend = &bridge->Config.Backend;

    atomic_store_explicit(&record->Device, current->Config.Device, memory_order_relaxed);
    atomic_store_explicit(&record->Port, current->Config.Port, memory_order_relaxed);
    atomic_store_explicit(&record->InstanceId, current->Binding.InstanceId, memory_order_relaxed);
    return backend->TxAcquire(
        backend->Context,
        current->Config.Device,
        current->Config.Port,
        current->Binding.InstanceId,
        &record->Token
    );
}

// Copies the frame into the acquired adapter slot and submits it. Any failure
// cancels the slot and ends the frame with the error.
static void
__EgressSubmit(
    _In_ NetBridge_t* bridge,
    _In_ uint32_t     recordIndex,
    _In_ uint32_t     length,
    _In_ uint64_t     now)
{
    const NetBridgeBackend_t* backend = &bridge->Config.Backend;
    NetBridgeTxRecord_t*      record = &bridge->Tx[recordIndex];
    uint64_t                  cookie;
    oserr_t                   oserr;

    // One copy, straight into the adapter slot. The slot size excludes
    // any private room of the driver.
    if (record->Token.Capacity < length) {
        NetBridgeTxCancelAdapterSlot(bridge, recordIndex, OS_EBUFFER, now);
        return;
    }

    oserr = NetPacketCopyTo(bridge->Packets, &record->Frame, 0, length, record->Token.Data, record->Token.Capacity);
    if (oserr != OS_EOK) {
        ERROR("NET-BRIDGE: copying the frame of transmit record %u failed: %u", recordIndex, oserr);
        NetBridgeTxCancelAdapterSlot(bridge, recordIndex, oserr, now);
        return;
    }

    cookie = NetBridgeTxBeginSubmit(bridge, recordIndex);
    oserr = backend->TxSubmit(
        backend->Context,
        NetBridgeTxGetDevice(record),
        NetBridgeTxGetPort(record),
        NetBridgeTxGetInstance(record),
        &record->Token,
        length,
        cookie
    );
    NetBridgeTxEndSubmit(bridge, recordIndex, oserr, now);
}

// Handles the frame at the head of the egress list of the next interface in
// turn: checks the interface and size, acquires an adapter slot, copies the
// frame into it and submits it. A busy adapter leaves the frame queued.
static void
__EgressRunOne(
    _In_ void*    context,
    _In_ uint64_t now)
{
    NetBridge_t*        bridge = context;
    NetInterface_t      current;
    uint32_t            recordIndex;
    uint32_t            interfaceSlot;
    uint32_t            length;
    enum NetPacketClass packetClass;
    oserr_t             oserr;

    // Pick the frame: the next interface in turn, then the class within it.
    // The turn moves on even if the frame stays queued, so a busy interface
    // does not get every pass.
    if (!__SelectInterface(bridge, now, &interfaceSlot)) {
        return;
    }

    packetClass = __PickClass(bridge, interfaceSlot);
    recordIndex = bridge->Egress[interfaceSlot][packetClass].Head;
    bridge->EgressNextInterfaceSlot = (interfaceSlot + 1) % NET_BRIDGE_MAX_INTERFACES;

    // A frame that can no longer be sent leaves the list with its error.
    oserr = __EgressCheckFrame(bridge, recordIndex, &current, &length);
    if (oserr != OS_EOK) {
        (void)__RemoveHead(bridge, interfaceSlot, packetClass);
        NetBridgeTxFinishLocal(bridge, recordIndex, oserr);
        return;
    }

    oserr = __EgressAcquire(bridge, &bridge->Tx[recordIndex], &current);
    if (oserr == OS_EBUSY) {
        // No adapter slot is free. The frame stays at the head of the list of
        // its interface, and everything else runs until a result of that
        // interface frees an adapter slot (NetBridgeEgressSlotFreed) or its
        // retry time is reached.
        bridge->EgressBusyUntil[interfaceSlot] = now + bridge->Config.RetryNanoseconds;
        bridge->Worker.TxBusy++;
        return;
    }

    // Any other outcome takes the frame out of the list. From here it either
    // reaches the adapter or ends with an error.
    (void)__RemoveHead(bridge, interfaceSlot, packetClass);
    if (oserr != OS_EOK) {
        NetBridgeTxFinishLocal(bridge, recordIndex, oserr);
        return;
    }
    __EgressSubmit(bridge, recordIndex, length, now);
}

void
NetBridgeGetEgressSource(
    _In_  NetBridge_t*          bridge,
    _Out_ NetSchedulerSource_t* sourceOut)
{
    *sourceOut = (NetSchedulerSource_t) {
        .Context = bridge,
        .HasWork = __EgressHasWork,
        .RunOne = __EgressRunOne,
        .NextDeadline = __EgressNextDeadline
    };
}

void
NetBridgeEgressSlotFreed(
    _In_ NetBridge_t* bridge,
    _In_ uint32_t     interfaceSlot)
{
    bridge->EgressBusyUntil[interfaceSlot] = 0;
}

/**
 * Cancelling the frames that still wait.
 */

void
NetBridgeCancelQueued(
    _In_ NetBridge_t* bridge)
{
    enum NetPacketClass packetClass;
    uint32_t            interfaceSlot;
    uint32_t            recordIndex;

    for (interfaceSlot = 0; interfaceSlot < NET_BRIDGE_MAX_INTERFACES; interfaceSlot++) {
        for (packetClass = NET_PACKET_CLASS_DATA; packetClass <= NET_PACKET_CLASS_CONTROL; packetClass++) {
            while (!NetIndexListIsEmpty(&bridge->Egress[interfaceSlot][packetClass])) {
                recordIndex = __RemoveHead(bridge, interfaceSlot, packetClass);
                NetBridgeTxFinishLocal(bridge, recordIndex, OS_ECANCELLED);
            }
        }
        bridge->EgressBusyUntil[interfaceSlot] = 0;
    }
}
