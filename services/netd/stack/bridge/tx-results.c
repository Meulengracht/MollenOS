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
 * bridge.h). Every other function runs on the stack worker.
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
    uint64_t             identity;

    // A cookie of this bridge never has generation zero, and its index names a
    // record. Anything else cannot be a result of a transmit in progress.
    NetBridgeTxSplitCookie(cookie, &generation, &recordIndex);
    if (!NetSlotIsInRange(recordIndex, generation, bridge->Config.TxRecords)) {
        NetBridgeIncrement(&bridge->Hook.TxHooksStale);
        return;
    }

    record = &bridge->Tx[recordIndex];

    // The identity is checked and taken in one step. A result is only valid
    // for the use that issued the cookie, once the frame is on its way to the
    // adapter. The acquire load makes the device and port, written before that
    // phase was published, visible.
    identity = atomic_load_explicit(&record->Identity, memory_order_acquire);
    for (;;) {
        enum NetBridgeTxPhase phase = NetBridgeTxIdentityGetPhase(identity);

        if (NetBridgeTxIdentityGetGeneration(identity) != generation ||
            (phase != NET_BRIDGE_TX_PHASE_SUBMITTING && phase != NET_BRIDGE_TX_PHASE_SUBMITTED &&
             phase != NET_BRIDGE_TX_PHASE_FAILED) ||
            NetBridgeTxGetDevice(record) != device || NetBridgeTxGetPort(record) != port ||
            NetBridgeTxGetInstance(record) != instance) {
            NetBridgeIncrement(&bridge->Hook.TxHooksStale);
            return;
        }

        if (phase == NET_BRIDGE_TX_PHASE_FAILED) {
            // Submit said it failed, but the adapter reports a result. We cannot
            // tell which side still uses the slot, so nothing is guessed.
            NetBridgeIncrement(&bridge->Hook.TxHooksUnexpected);
            NetBridgeFault(bridge, "transmit result after a failed submit");
            return;
        }

        if ((identity & NET_BRIDGE_TX_IDENTITY_HAS_RESULT) != 0) {
            NetBridgeIncrement(&bridge->Hook.TxHooksDuplicate);
            return;
        }

        // Take the result. If the stack worker changed the phase in the
        // meantime, the identity is read again and everything is checked again.
        if (atomic_compare_exchange_weak_explicit(&record->Identity, &identity,
                                                  identity | NET_BRIDGE_TX_IDENTITY_HAS_RESULT,
                                                  memory_order_acq_rel, memory_order_acquire)) {
            break;
        }
    }

    atomic_store_explicit(&record->AdapterStatus, (int_least32_t)status, memory_order_relaxed);
    if (!NetBridgePushRecord(bridge, &bridge->TxAdapterResults, recordIndex, "adapter result")) {
        return;
    }
    NetBridgeWakeWorker(bridge);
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

    return NetRingGetCount(&bridge->TxLocalResults) != 0 ||
           NetRingGetCount(&bridge->TxAdapterResults) != 0 ||
           __CancelPendingDue(bridge, now, &recordIndex);
}

// The earliest retry time of a failed cancel.
static uint64_t
__TxResultNextDeadline(
    _In_ void* context)
{
    NetBridge_t* bridge = context;
    uint64_t     deadline = NET_TIME_NONE;
    uint32_t     i;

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
// has been delivered and its adapter slot is settled.
static void
__TxResultRunOne(
    _In_ void*    context,
    _In_ uint64_t now)
{
    NetBridge_t*         bridge = context;
    NetBridgeTxRecord_t* record;
    uint32_t             recordIndex;
    oserr_t              status;

    // A cancel that failed earlier is tried again first, since the record
    // cannot finish before the slot is settled. A cancel that works moves the
    // record to the local results with the status it already has.
    if (__CancelPendingDue(bridge, now, &recordIndex)) {
        NetBridgeTxCancelAdapterSlot(bridge, recordIndex, bridge->Tx[recordIndex].LocalStatus, now);
        return;
    }

    // Results of frames that never reached the adapter come before the
    // results of the adapter.
    if (NetRingPop(&bridge->TxLocalResults, &recordIndex)) {
        record = &bridge->Tx[recordIndex];
        status = record->LocalStatus;
    } else if (NetRingPop(&bridge->TxAdapterResults, &recordIndex)) {
        record = &bridge->Tx[recordIndex];
        if (record->State != NET_BRIDGE_TX_SUBMITTED) {
            ERROR("NET-BRIDGE: transmit record %u has an adapter result in state %u",
                  recordIndex, (uint32_t)record->State);
            NetBridgeFault(bridge, "transmit result for a record that was not submitted");
            return;
        }
        status = (oserr_t)atomic_load_explicit(&record->AdapterStatus, memory_order_relaxed);
    } else {
        return;
    }

    // A freed adapter slot is progress, so a busy adapter of that interface is
    // tried at once.
    NetBridgeEgressSlotFreed(bridge, record->Binding.Interface.Slot);
    bridge->Worker.TxResults++;
    record->Completion.Function(record->Completion.Context, record->Completion.Cookie, status);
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
