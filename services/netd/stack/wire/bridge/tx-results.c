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
 * Transmit results of the bridge: the hook that takes the result of the
 * adapter, the retry of a cancel that failed, and the delivery of every result
 * to the completion function, after which the transmit record is freed.
 *
 * NetBridgeOnTransmitted is a hook and follows the rules of the hook side (see
 * bridge.h).
 */

#include "bridge-private.h"
#include <ddk/utils.h>

void
NetBridgeOnTransmitted(
    _In_ void*    context,
    _In_ uuid_t   device,
    _In_ uint32_t port,
    _In_ uint64_t instance,
    _In_ uint64_t cookie,
    _In_ oserr_t  status)
{
    NetBridge_t*         bridge = context;
    NetBridgeTxRecord_t* record;
    uint32_t             recordIndex;
    uint32_t             generation;

    // A cookie of this bridge never has generation zero, and its index names a
    // record. Anything else cannot be a result of a transmit in progress.
    NetBridgeTxSplitCookie(cookie, &generation, &recordIndex);
    if (!NetSlotIsInRange(recordIndex, generation, bridge->Config.TxRecords)) {
        bridge->Worker.TxHooksStale++;
        return;
    }

    record = &bridge->Tx[recordIndex];

    // The result must belong to the use of the record that issued the cookie, and
    // come from the adapter instance that got the frame.
    if (record->Generation != generation ||
        record->Device != device || record->Port != port || record->InstanceId != instance) {
        bridge->Worker.TxHooksStale++;
        return;
    }

    // The first result waits for its delivery. A second one changes nothing.
    if (record->State == NET_BRIDGE_TX_RESULT_READY) {
        bridge->Worker.TxHooksDuplicate++;
        return;
    }

    // In every other state the adapter does not have the frame: it is still being
    // written, it was given up, or its result was delivered.
    if (record->State != NET_BRIDGE_TX_SUBMITTED) {
        bridge->Worker.TxHooksStale++;
        return;
    }

    record->AdapterStatus = status;
    record->State = NET_BRIDGE_TX_RESULT_READY;
    NetIndexListAppend(&bridge->TxAdapterResults, bridge->TxLinks, recordIndex);
}

// Tells if a result waits for its delivery.
static bool
__HasResult(
    _In_ NetBridge_t* bridge)
{
    return bridge->TxAdapterResults.Head != NET_SLOT_NONE;
}

// Finds a record whose failed cancel is due for another try.
static bool
__CancelPendingDue(
    _In_  NetBridge_t* bridge,
    _In_  uint64_t     now,
    _Out_ uint32_t*    recordIndexOut)
{
    uint32_t i;

    if (bridge->TxCancelPending == 0) {
        return false;
    }

    for (i = 0; i < bridge->Config.TxRecords; i++) {
        if (bridge->Tx[i].State == NET_BRIDGE_TX_CANCEL_PENDING && bridge->Tx[i].RetryAt <= now) {
            *recordIndexOut = i;
            return true;
        }
    }
    return false;
}

// Tells if a result waits for delivery, or a failed cancel is due for another
// try.
static bool
__TxResultHasWork(
    _In_ void*    context,
    _In_ uint64_t now)
{
    NetBridge_t* bridge = context;
    uint32_t     recordIndex;

    return __HasResult(bridge) || __CancelPendingDue(bridge, now, &recordIndex);
}

// A result that waits is due at once, and a failed cancel at its retry time. The
// hook can report a result after the pass, when the worker visits the ports. The
// worker asks for the deadlines after that, so it does not sleep on the result.
static uint64_t
__TxResultNextDeadline(
    _In_ void* context)
{
    NetBridge_t* bridge = context;
    uint64_t     deadline = NET_TIME_NONE;
    uint32_t     i;

    if (__HasResult(bridge)) {
        return 0;
    }

    if (bridge->TxCancelPending == 0) {
        return deadline;
    }

    for (i = 0; i < bridge->Config.TxRecords; i++) {
        if (bridge->Tx[i].State == NET_BRIDGE_TX_CANCEL_PENDING && bridge->Tx[i].RetryAt < deadline) {
            deadline = bridge->Tx[i].RetryAt;
        }
    }
    return deadline;
}

// Delivers one transmit result to the completion function, or retries one
// cancellation that failed earlier. A record is freed only after its result
// has been delivered or its adapter slot was given back.
static void
__TxResultRunOne(
    _In_ void*    context,
    _In_ uint64_t now)
{
    NetBridge_t*         bridge = context;
    NetBridgeTxRecord_t* record;
    uint32_t             recordIndex;

    // A cancel that failed earlier is tried again first. The sender of that
    // frame was told when the frame was given up, so a cancel that works only
    // frees the record.
    if (__CancelPendingDue(bridge, now, &recordIndex)) {
        NetBridgeTxCancelAdapterSlot(bridge, recordIndex, now + bridge->Config.RetryNanoseconds);
        return;
    }

    if (!__HasResult(bridge)) {
        return;
    }
    recordIndex = bridge->TxAdapterResults.Head;
    NetIndexListRemove(&bridge->TxAdapterResults, bridge->TxLinks, recordIndex);

    // The record keeps its state until the completion function has returned. That
    // function can begin a frame, which must get another record.
    record = &bridge->Tx[recordIndex];
    bridge->Worker.TxResults++;
    record->Completion.Function(record->Completion.Context, record->Completion.Cookie, record->AdapterStatus);
    NetBridgeTxFree(bridge, recordIndex);
}

void
NetBridgeGetTxResultSource(
    _In_  NetBridge_t*          bridge,
    _Out_ NetSchedulerSource_t* sourceOut)
{
    *sourceOut = (NetSchedulerSource_t) {
        .Context = bridge,
        .HasWork = __TxResultHasWork,
        .RunOne = __TxResultRunOne,
        .NextDeadline = __TxResultNextDeadline
    };
}
