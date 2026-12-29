/**
 * MollenOS
 *
 * Copyright 2026, Philip Meulengracht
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
 * One-shot interrupt line hold state machine and default event handler.
 */

#undef __MODULE
#define __MODULE "INIF"
//#define __TRACE

#include <debug.h>
#include <interrupts_controller/controller.h>
#include <arch/types.h>
#include <interrupts/resources.h>
#include <memoryspace.h>
#include "internal.h"

/**
 * The fast handler of a one-shot reservation that was bound without one
 * (docs/interrupt-oneshot-design.md, O3). Dispatch calls it in place of a
 * driver's handler, with the kernel's copy of the resource table as context.
 * The line is masked already, so the only work is to wake the driver's thread
 * through the event. The thread silences the device and then acknowledges.
 * It always answers handled, so the line stays masked even if the signal
 * fails. Unmasking a level line that nobody silences would give an interrupt
 * storm.
 */
irqstatus_t
InterruptDefaultHandler(
    _In_ InterruptFunctionTable_t* table,
    _In_ void*                     context)
{
    InterruptResourceTable_t* resources = context;
    oserr_t                   status;

    // OS_EINCOMPLETE and OS_EOK both mean that the event is signalled.
    status = table->EventSignal(resources->HandleResource);
    if (status != OS_EOK && status != OS_EINCOMPLETE) {
        ERROR("InterruptDefaultHandler: signalling event %u failed: %u",
              resources->HandleResource, status);
    }
    TRACE("InterruptDefaultHandler: event %u signalled", resources->HandleResource);
    return IRQSTATUS_HANDLED;
}

// Checks the routing of a reservation with INTERRUPT_ONESHOT (O7). Kernel
// handlers silence their own device and have no thread that could
// acknowledge. For every other reservation the controller of the line decides
// (InterruptControllerCheckOneShot).
oserr_t
InterruptCheckOneShotLine(
    _In_ const InterruptControllerResource_t* routing,
    _In_ unsigned int                         flags)
{
    oserr_t status;

    if (flags & INTERRUPT_KERNEL) {
        WARNING("InterruptCheckOneShotLine: table index %u is a kernel reservation and can't be one-shot",
                routing->TableIndex);
        return OS_ENOTSUPPORTED;
    }

    status = InterruptControllerCheckOneShot(routing);
    if (status != OS_EOK) {
        WARNING("InterruptCheckOneShotLine: line %d, table index %u can't be one-shot: %u",
                routing->Line, routing->TableIndex, status);
    }
    return status;
}

// Waits until no dispatch on another CPU is between its mask and its decision
// (Running), and returns the hold state it found. The caller holds
// g_interruptTableLock, so the only other writer is the dispatch, which runs
// with interrupts off and calls only fast handlers. The wait is therefore
// short. On one CPU the state is never Running here. This is the wait of
// Linux's irq_finalize_oneshot. Like any wait with interrupts off, it answers
// memory synchronization requests of other CPUs while it waits.
uint32_t
InterruptWaitForDispatch(
    _In_ InterruptTableEntry_t* slot)
{
    uint32_t state = atomic_load(&slot->HoldState);

    while (LOWORD(state) == __HoldRunning) {
        MemorySpaceSyncProcessPending();
        state = atomic_load(&slot->HoldState);
    }
    return state;
}

// Marks the hold of a one-shot slot as Running for a change under
// g_interruptTableLock, after any running dispatch has finished, and returns
// the hold state from before. A dispatch that starts meanwhile runs no
// handler, so the line's enabled state and EnabledCount stay as the dispatch
// read them while it runs. InterruptEndHoldChange stores the new state.
uint32_t
InterruptBeginHoldChange(
    _In_ InterruptTableEntry_t* slot)
{
    uint32_t state;

    do {
        state = InterruptWaitForDispatch(slot);
    } while (!atomic_compare_exchange_strong(&slot->HoldState, &state, __HOLD_RUNNING));
    return state;
}

// Stores the hold state after entry was enabled or disabled on a one-shot
// slot (K4). Every way out of a reservation comes here: a driver's disable,
// the release, the reap after a process ended and the bus detach. A failed
// change keeps the hold as it was. Otherwise:
// - If entry held the line, the hold ends. When other entries stay enabled the
//   line is unmasked, so they are served again. After the last disable the
//   controller has switched the line off already, and it is not unmasked.
// - Otherwise the hold stays as it was. Only an enabled entry can hold the
//   line, so a slot with EnabledCount 0 is always idle, and the next first
//   enable starts from a clean state.
// The state is set to Idle before the unmask. Once the line is unmasked a
// new delivery may come at once on another CPU, and it must find the slot
// idle.
void
InterruptEndHoldChange(
    _In_ InterruptTableEntry_t* slot,
    _In_ SystemInterrupt_t*     entry,
    _In_ uint32_t               previous,
    _In_ oserr_t                status)
{
    int heldByEntry = LOWORD(previous) == __HoldHeld && HIWORD(previous) == HIWORD(entry->Id);

    if (status != OS_EOK || !heldByEntry) {
        atomic_store(&slot->HoldState, previous);
        return;
    }

    atomic_store(&slot->HoldState, __HOLD_IDLE);
    if (slot->EnabledCount != 0) {
        InterruptControllerUnmaskLine(&entry->Routing);
    }
}

oserr_t
InterruptEndHold(
    _In_ uuid_t id)
{
    InterruptTableEntry_t* slot;
    SystemInterrupt_t*     entry;
    uint32_t               state;

    if (InterruptGetActiveStatus() || id == UUID_INVALID || LOWORD(id) >= MAX_SUPPORTED_INTERRUPTS) {
        WARNING("InterruptEndHold: invalid interrupt id %u or interrupt context", id);
        return OS_EINVALPARAMS;
    }

    // The order of the steps under the table lock:
    // 1. Find the reservation. A reservation that is gone was released, and
    //    the release ended its hold already (O13: OS_EOK).
    // 2. Wait while a dispatch on another CPU runs between its mask and its
    //    decision. Without the wait, the dispatch could record its hold after
    //    this call found none, and the line would stay masked.
    // 3. If this reservation holds the line, set the slot idle and only then
    //    unmask, so a delivery that comes at once finds it idle.
    // The steps take no Updating mark, so another update of the reservation
    // never makes an acknowledge fail.
    SpinlockAcquireIrq(&g_interruptTableLock);
    entry = InterruptFindLocked(id, &slot);
    if (entry == NULL) {
        SpinlockReleaseIrq(&g_interruptTableLock);
        TRACE("InterruptEndHold: id %u is gone, nothing is held", id);
        return OS_EOK;
    }

    if ((entry->Flags & INTERRUPT_KERNEL) || entry->Owner != InterruptCurrentOwner()) {
        SpinlockReleaseIrq(&g_interruptTableLock);
        WARNING("InterruptEndHold: id %u is not a reservation of the caller", id);
        return OS_ENOENT;
    }

    state = InterruptWaitForDispatch(slot);
    if (LOWORD(state) != __HoldHeld || HIWORD(state) != HIWORD(entry->Id)) {
        SpinlockReleaseIrq(&g_interruptTableLock);
        TRACE("InterruptEndHold: id %u holds nothing", id);
        return OS_EOK;
    }

    atomic_store(&slot->HoldState, __HOLD_IDLE);
    InterruptControllerUnmaskLine(&entry->Routing);
    SpinlockReleaseIrq(&g_interruptTableLock);
    return OS_EOK;
}

// Dispatch of a one-shot slot (K3, docs/interrupt-oneshot-design.md, O2). The
// order is Linux's fast EOI flow (handle_fasteoi_irq):
// 1. Change the hold from Idle to Running. If it was not idle, the line is
//    held already, or a change under the table lock runs. This delivery was
//    in flight before the mask, so no handler runs.
// 2. Mask the line before the handlers.
// 3. Run the handlers as on any other slot.
// 4. A handler answered handled: the line stays masked and the slot is held
//    by that entry. Otherwise unmask and go back to Idle. A line whose last
//    entry is disabled is switched off and stays so, as Linux leaves a line
//    without an action masked.
// The caller sends the EOI after this.
void
InterruptHandleOneShot(
    _In_ InterruptTableEntry_t* slot,
    _In_ SystemInterrupt_t*     first)
{
    SystemInterrupt_t* holder;
    uint32_t           idle = __HOLD_IDLE;

    if (!atomic_compare_exchange_strong(&slot->HoldState, &idle, __HOLD_RUNNING)) {
        return;
    }

    InterruptControllerMaskLine(&first->Routing);
    holder = InterruptRunHandlers(first);
    if (holder != NULL) {
        atomic_store(&slot->HoldState, __HOLD_STATE(__HoldHeld, holder->Id));
        return;
    }

    // EnabledCount changes only while the hold is Running for a change under
    // the table lock (InterruptBeginHoldChange), so it can't change while this
    // runs.
    if (slot->EnabledCount != 0) {
        InterruptControllerUnmaskLine(&first->Routing);
    }
    atomic_store(&slot->HoldState, __HOLD_IDLE);
}
