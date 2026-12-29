/**
 * MollenOS
 *
 * Copyright 2011, Philip Meulengracht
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
 * Sparse interrupt vector table, slot penalties, the count of table walks on
 * each CPU, and retired-entry reclamation.
 */

#undef __MODULE
#define __MODULE "INIF"
//#define __TRACE

#include <assert.h>
#include <arch/types.h>
#include <component/cpu.h>
#include <debug.h>
#include <heap.h>
#include <machine.h>
#include "internal.h"

_Static_assert(sizeof(InterruptTableEntry_t) % SPARSE_ARRAY_ALIGNMENT == 0,
               "interrupt table entries must keep every entry 8-byte aligned in a leaf");

// Interrupt IDs keep the table index in their low 16 bits, and group handles
// keep INTERRUPT_GROUP_TAG there. No table index may reach the tag.
_Static_assert(MAX_SUPPORTED_INTERRUPTS <= INTERRUPT_GROUP_TAG,
               "table indexes must stay below the interrupt group tag");

// The table is a sparse array of MAX_SUPPORTED_INTERRUPTS entries, indexed by
// the table index of an interrupt. Each leaf holds 256 entries. Leaf 0 is
// static, so the first 256 indices (all of them on x86) never allocate.
// Other leaves are allocated on first reservation and kept until reboot, so
// an entry address never changes once it exists.
// Access rules:
// - Interrupt handlers and code holding g_interruptTableLock only call
//   sparse_array_lookup. A missing leaf reads as a zeroed entry: no
//   descriptor, penalty 0, not sharable, enabled count 0.
// - Code that writes an entry calls InterruptReserveTableEntry before taking
//   the lock, as a missing leaf is allocated there.
sparse_array_t               g_interruptTable;
static sparse_array_leaf_t   g_interruptTableLeaves[__INTERRUPT_LEAF_COUNT];
static _Alignas(SPARSE_ARRAY_ALIGNMENT) InterruptTableEntry_t g_interruptTableFirstLeaf[__INTERRUPT_LEAF_ENTRIES];
Spinlock_t                   g_interruptTableLock = OS_SPINLOCK_INIT;

// Entries that left the table, but that a running walk may still use. They are
// freed once every CPU is past the removal (internal.h describes how that is
// known). g_lastRetired is the number of the entry retired last. It counts up from
// 1 and has 64 bits, so it never wraps. g_interruptTableLock guards both.
static SystemInterrupt_t*    g_retiredInterrupts;
static uint64_t              g_lastRetired;
_Atomic(int)                 g_retiredGroupEnabled;

// Starts a walk of the interrupt table on this CPU. The CPU has a core record at
// this point, as CpuCoreEnterInterrupt has used it already.
void
InterruptReadEnter(void)
{
    CpuInterruptWalks_t* walks = CpuCoreInterruptWalks(CpuCoreCurrent());

    // Count this walk before loading any table pointer. Cleanup must see that
    // the walk could still be using an entry that it is about to remove.
    atomic_fetch_add(&walks->Depth, 1);
}

void
InterruptReadExit(void)
{
    CpuInterruptWalks_t* walks = CpuCoreInterruptWalks(CpuCoreCurrent());

    // The device handler and bus handler must finish before this call. Cleanup
    // can remove their mappings once Depth is zero. The walk inside another
    // one only subtracts, as the outer walk still uses what it loaded.
    if (atomic_fetch_sub(&walks->Depth, 1) == 1) {
        atomic_fetch_add(&walks->Finished, 1);
    }
}

void
InterruptRetire(
    _In_ SystemInterrupt_t* entry)
{
    // The caller must hold the table lock, and must have held it since it took
    // the entry out of the table. Queue the removed entry for cleanup after any
    // running handler has finished using it.
    entry->RetiredNumber = ++g_lastRetired;
    entry->RetiredLink = g_retiredInterrupts;
    g_retiredInterrupts = entry;
}

// Returns the number of the entry that was retired last, or 0 when there was none.
// Every entry up to this number has left the table when this returns.
uint64_t
InterruptGetLastRetired(void)
{
    uint64_t lastNumber;

    SpinlockAcquireIrq(&g_interruptTableLock);
    lastNumber = g_lastRetired;
    SpinlockReleaseIrq(&g_interruptTableLock);
    return lastNumber;
}

oserr_t
InterruptTableConstruct(void)
{
    // Runs once during boot, before any interrupt is reserved. Until then
    // the zeroed array has no capacity, and every lookup returns NULL.
    if (sparse_array_construct_static(
            &g_interruptTable,
            sizeof(InterruptTableEntry_t),
            __INTERRUPT_LEAF_ENTRIES,
            MAX_SUPPORTED_INTERRUPTS,
            g_interruptTableLeaves,
            __INTERRUPT_LEAF_COUNT) != 0) {
        ERROR("InterruptTableConstruct: constructing the table of %u entries failed",
              (unsigned int)MAX_SUPPORTED_INTERRUPTS);
        return OS_EINVALPARAMS;
    }

    if (sparse_array_set(&g_interruptTable, 0, g_interruptTableFirstLeaf) != 0) {
        ERROR("InterruptTableConstruct: installing the static first leaf failed");
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

// Returns the table entry at index, allocating its leaf when it is missing.
// This is the one place that checks a table index against the table size.
// May allocate, so never call it from interrupt context or while holding
// g_interruptTableLock.
oserr_t
InterruptReserveTableEntry(
    _In_  uint32_t                index,
    _Out_ InterruptTableEntry_t** slotOut)
{
    void* element;

    if (index >= MAX_SUPPORTED_INTERRUPTS) {
        ERROR("InterruptReserveTableEntry: invalid table index %u", index);
        return OS_EINVALPARAMS;
    }

    // With a valid index, the only way the reserve can fail is a failed leaf
    // allocation.
    if (sparse_array_reserve(&g_interruptTable, index, &element) != 0) {
        ERROR("InterruptReserveTableEntry: allocating the leaf of table index %u failed", index);
        return OS_EOOM;
    }
    *slotOut = element;
    return OS_EOK;
}

// Returns the table entry of a reservation that is linked into the table.
// Its leaf was reserved before the link was made, so NULL means the table is
// broken. That is logged and asserted, and callers stop with an error.
InterruptTableEntry_t*
InterruptGetLinkedTableEntry(
    _In_ uuid_t id)
{
    InterruptTableEntry_t* slot = sparse_array_lookup(&g_interruptTable, LOWORD(id));

    if (slot == NULL) {
        ERROR("InterruptGetLinkedTableEntry: id %u has no table entry", id);
    }
    assert(slot != NULL);
    return slot;
}

// Finds the reservation with this ID. Must be called with g_interruptTableLock
// held, and the results are only valid while it is held. The low bits of the ID
// select the slot. Several reservations can share it, so the full ID is
// compared. Returns NULL for an unknown ID, also when the slot has no leaf yet.
// slotOut may be NULL. Otherwise it receives the slot, or NULL without a leaf.
SystemInterrupt_t*
InterruptFindLocked(
    _In_      uuid_t                  id,
    _Out_Opt_ InterruptTableEntry_t** slotOut)
{
    InterruptTableEntry_t* slot = sparse_array_lookup(&g_interruptTable, LOWORD(id));
    SystemInterrupt_t*     entry = NULL;

    if (slot != NULL) {
        entry = atomic_load(&slot->Descriptor);
    }
    while (entry != NULL && entry->Id != id) {
        entry = atomic_load(&entry->Link);
    }

    if (slotOut != NULL) {
        *slotOut = slot;
    }
    return entry;
}

// Must be called with g_interruptTableLock held.
void
InterruptReleasePenaltyLocked(
    _In_ SystemInterrupt_t* entry)
{
    InterruptTableEntry_t* tableEntry;

    if (!entry->HasPenalty) {
        return;
    }

    tableEntry = InterruptGetLinkedTableEntry(entry->Id);
    if (tableEntry == NULL) {
        return;
    }

    entry->HasPenalty = 0;
    if (tableEntry->Penalty > 0) {
        tableEntry->Penalty--;
    }
    if (tableEntry->Penalty == 0) {
        // The next first reservation decides both again.
        tableEntry->Sharable = 0;
        atomic_store(&tableEntry->OneShot, 0);
    }
}

// Releases the penalty of the retired entries up to lastNumber, and takes those
// without InterruptGet references off the list. Returns them linked through
// RetiredLink. The caller holds g_interruptTableLock and knows that no walk uses
// these entries any more.
static SystemInterrupt_t*
__TakeRetiredLocked(
    _In_ uint64_t lastNumber)
{
    SystemInterrupt_t* retired = g_retiredInterrupts;
    SystemInterrupt_t* next;
    SystemInterrupt_t* reclaimable = NULL;

    // Keep descriptors on the retired list while InterruptGet references exist.
    // These references protect the identity fields. The walk counters of the
    // CPUs protect the handler mappings separately.
    g_retiredInterrupts = NULL;
    while (retired != NULL) {
        next = retired->RetiredLink;
        if (retired->RetiredNumber > lastNumber) {
            // Retired later, so a walk can still use it.
            retired->RetiredLink = g_retiredInterrupts;
            g_retiredInterrupts = retired;
            retired = next;
            continue;
        }

        // No table walk still uses this removed entry, so its reservation no
        // longer needs to count against new users of the slot.
        InterruptReleasePenaltyLocked(retired);
        if (atomic_load(&retired->References) == 0) {
            retired->RetiredLink = reclaimable;
            reclaimable = retired;
        } else {
            retired->RetiredLink = g_retiredInterrupts;
            g_retiredInterrupts = retired;
        }
        retired = next;
    }
    return reclaimable;
}

// Frees the entries that __TakeRetiredLocked returned. Call without the lock.
static void
__FreeRetired(
    _In_Opt_ SystemInterrupt_t* reclaimable)
{
    SystemInterrupt_t* next;
    oserr_t            status;

    while (reclaimable != NULL) {
        next = reclaimable->RetiredLink;
        status = InterruptReleaseBoundResources(reclaimable);
        if (status != OS_EOK) {
            ERROR("__FreeRetired: InterruptReleaseBoundResources id %u failed: %u",
                  reclaimable->Id, status);
        }
        kfree(reclaimable);
        reclaimable = next;
    }
}

// Looks at Depth of every CPU once. Returns 1 when one of them is inside a walk.
static int
__IsAnyCpuWalking(void)
{
    SystemCpuCore_t* core;

    for (core = GetMachine()->Processor.Cores; core != NULL; core = CpuCoreNext(core)) {
        if (atomic_load(&CpuCoreInterruptWalks(core)->Depth) != 0) {
            return 1;
        }
    }
    return 0;
}

// Releases the penalty of every retired entry and frees those that have no
// InterruptGet references left. Never waits. Returns OS_EBUSY, with nothing
// changed, when a CPU is inside a handler, as the handler can still use a
// retired entry. A handler that calls this counts too. Returns OS_EOK when the
// reclaim ran or when there was nothing to reclaim. Entries that still have
// references then stay on the list without their penalty.
oserr_t
InterruptReclaimRetired(void)
{
    SystemInterrupt_t* reclaimable;

    SpinlockAcquireIrq(&g_interruptTableLock);

    // The usual case. Reading the counters of the other CPUs would slow down
    // their next interrupt, so do it only when there is an entry to free.
    if (g_retiredInterrupts == NULL) {
        SpinlockReleaseIrq(&g_interruptTableLock);
        return OS_EOK;
    }

    // Each entry on the list left the table under the lock that is held here, so
    // before any CPU is looked at. A CPU that is outside a walk now can only start
    // walks that no longer find the entries. That stays true while the next CPUs
    // are looked at, so the CPUs need not be outside a walk at the same time.
    if (__IsAnyCpuWalking()) {
        SpinlockReleaseIrq(&g_interruptTableLock);
        return OS_EBUSY;
    }
    reclaimable = __TakeRetiredLocked(g_lastRetired);
    SpinlockReleaseIrq(&g_interruptTableLock);

    __FreeRetired(reclaimable);
    return OS_EOK;
}

// Does the same for the entries up to lastNumber, without looking at the CPUs. Call
// it only after a wait that began when lastNumber was already the last number. Later
// entries stay for a later reclaim, as a walk that the wait did not see can use them.
void
InterruptReclaimRetiredUpTo(
    _In_ uint64_t lastNumber)
{
    SystemInterrupt_t* reclaimable;

    SpinlockAcquireIrq(&g_interruptTableLock);
    reclaimable = __TakeRetiredLocked(lastNumber);
    SpinlockReleaseIrq(&g_interruptTableLock);

    __FreeRetired(reclaimable);
}

oserr_t
InterruptIncreasePenalty(
    _In_ int tableIndex)
{
    InterruptTableEntry_t* slot;
    oserr_t                status;

    if (tableIndex < 0 || tableIndex >= MAX_SUPPORTED_INTERRUPTS) {
        WARNING("InterruptIncreasePenalty: invalid table index %d", tableIndex);
        return OS_EINVALPARAMS;
    }

    status = InterruptReserveTableEntry((uint32_t)tableIndex, &slot);
    if (status != OS_EOK) {
        return status;
    }

    SpinlockAcquireIrq(&g_interruptTableLock);
    slot->Penalty++;
    SpinlockReleaseIrq(&g_interruptTableLock);
    return OS_EOK;
}

// Returns the penalty of a slot: its reservations plus the penalties from
// InterruptIncreasePenalty. Returns INTERRUPT_NONE when the slot can't be reserved,
// as it has a penalty and is not sharable, or when the table has no such index.
int
InterruptGetPenalty(
    _In_ uint32_t tableIndex)
{
    InterruptTableEntry_t* slot;
    int                    penalty = 0;

    if (tableIndex >= MAX_SUPPORTED_INTERRUPTS) {
        WARNING("InterruptGetPenalty: invalid table index %u", tableIndex);
        return INTERRUPT_NONE;
    }

    // A missing leaf means penalty 0, which any caller may use.
    SpinlockAcquireIrq(&g_interruptTableLock);
    slot = sparse_array_lookup(&g_interruptTable, tableIndex);
    if (slot != NULL) {
        penalty = slot->Penalty;
        if (slot->Sharable == 0 && penalty > 0) {
            penalty = INTERRUPT_NONE;
        }
    }
    SpinlockReleaseIrq(&g_interruptTableLock);
    return penalty;
}

SystemInterrupt_t*
InterruptGet(
    _In_ uuid_t id)
{
    SystemInterrupt_t* entry;

    if (LOWORD(id) >= MAX_SUPPORTED_INTERRUPTS) {
        return NULL;
    }

    SpinlockAcquireIrq(&g_interruptTableLock);
    entry = InterruptFindLocked(id, NULL);
    if (entry != NULL) {
        atomic_fetch_add(&entry->References, 1);
    }
    SpinlockReleaseIrq(&g_interruptTableLock);
    return entry;
}

void
InterruptPut(
    _In_ SystemInterrupt_t* entry)
{
    oserr_t status;

    if (entry == NULL) {
        return;
    }

    // This can run in interrupt context, so it never waits. If the reclaim
    // backs off, the next reclaim frees the entry.
    atomic_fetch_sub(&entry->References, 1);
    status = InterruptReclaimRetired();
    if (status != OS_EOK) {
        TRACE("InterruptPut: a handler is running, retired entries are kept");
    }
}
