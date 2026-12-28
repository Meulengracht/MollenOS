/**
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
 * Private definitions shared only among files in kernel/interrupts/core/.
 */

#ifndef __VALI_INTERRUPTS_CORE_INTERNAL_H__
#define __VALI_INTERRUPTS_CORE_INTERNAL_H__

#include <arch/interrupts.h>
#include <arch/platform.h>
#include <ds/sparse_array.h>
#include <interrupts/interrupts.h>
#include <interrupts_core/core.h>
#include <spinlock.h>
#include <stdatomic.h>

/**
 * @brief Which code runs as the fast handler of a bound user reservation.
 * Driver: the driver's own handler, mapped into the kernel with its one-page
 * code window by InterruptResolveResources.
 * Default: the kernel's default handler of a one-shot line
 * (docs/interrupt-oneshot-design.md, O3). It signals the event of the
 * reservation and answers handled. Nothing of the driver is mapped, so unbind
 * and release only drop the event reference.
 */
typedef enum InterruptHandlerKind {
    InterruptHandlerDriver,
    InterruptHandlerDefault
} InterruptHandlerKind_t;

/**
 * @brief Lifecycle state of a reservation's handler binding and mappings.
 * Unbound: no handler or mappings are attached.
 * Bound: handler and all required mappings are installed; enabling is allowed.
 * CleanupPending: a bind or unbind left mappings behind that must be cleared
 * before enabling or binding again.
 */
typedef enum InterruptBindingState {
    InterruptBindingUnbound = 0,
    InterruptBindingBound,
    InterruptBindingCleanupPending
} InterruptBindingState_t;

/**
 * @brief Tracks whether the hardware controller slot for a reservation has
 * already been released. Prevents a retry from releasing the slot twice.
 */
typedef enum InterruptControllerSlotState {
    InterruptControllerSlotActive = 0,
    InterruptControllerSlotReleased
} InterruptControllerSlotState_t;

/**
 * @brief A reserved interrupt and the state used to run or remove its handler.
 * Several entries can share a hardware line. Group entries also hold the
 * bus handler and point to the group's shared enable flag.
 *
 * DispatchHandler and DispatchContext are what dispatch calls:
 *   Kernel handler:        the handler of the caller, with Context.
 *   Driver's fast handler: its mapped copy, with KernelResources.
 *   Default handler:       InterruptDefaultHandler, with KernelResources.
 * Both are NULL before a bind and after an unbind. Dispatch reads them without the
 * table lock, after it has seen Enabled set. This is safe because they never
 * change while a table walk can read them (__SetDispatchHandler in lifecycle.c).
 */
typedef struct SystemInterrupt {
    uuid_t                   Id;
    uuid_t                   Owner;
    // What InterruptBind mapped for a user reservation, and what unbind and
    // release must unmap. Empty for a kernel reservation.
    InterruptResourceTable_t KernelResources;
    // The group holds the bus handler reference. Unbind, or the detach after the
    // bus process ended, clears this pointer after a running bus handler finishes.
    struct InterruptBusHandler*      BusHandler;
    InterruptHandler_t               DispatchHandler;
    void*                            DispatchContext;
    // Set by InterruptBind for a user reservation. Kernel reservations keep
    // InterruptHandlerDriver and never map anything.
    InterruptHandlerKind_t           HandlerKind;
    // The context that the descriptor named at the reservation. Only a kernel
    // handler gets it.
    void*                            Context;
    unsigned int                     Flags;
    InterruptControllerResource_t    Routing;
    // A disabled entry can stay reserved to absorb late messages. Track a
    // successful controller release so a retry does not release it twice.
    InterruptControllerSlotState_t   SlotState;
    // Disabled entries stay in the table. Dispatch checks Enabled before reading
    // the handler, which lets other entries on a shared line keep running.
    _Atomic(int)                     Enabled;
    // Shared group enable flag, or NULL for a standalone kernel interrupt.
    _Atomic(int)*                    GroupEnabled;
    InterruptBindingState_t          BindingState;
    // Allows one update while the table lock is released to map resources or
    // wait for handlers. References keeps the entry alive during that time.
    int                              Updating;
    // InterruptGet() references keep a removed entry alive until callers release it.
    _Atomic(unsigned int)            References;
    // The interrupt path reads Link without the table lock. Keep it valid until
    // every table walk that could have seen it has finished.
    _Atomic(struct SystemInterrupt*) Link;
    struct SystemInterrupt*          RetiredLink;
    // The number InterruptRetire gave the entry. A wait only frees entries up to
    // the number it read before it looked at the CPUs.
    uint64_t                         RetiredNumber;
    // Counts this reservation against the slot until active table walks finish.
    int                              HasPenalty;
} SystemInterrupt_t;

// All handlers sharing one interrupt table slot, plus the counts used to decide
// whether the slot can be reserved and whether hardware delivery is needed.
// OneShot is decided by the first reservation of the slot, like Sharable, and
// says that the line is a one-shot line (docs/interrupt-oneshot-design.md).
// HoldState is the hold of a one-shot line (enum __HoldState). Dispatch reads
// both without the table lock.
// The entry is 32 bytes with 64-bit pointers and 24 bytes on i386.
typedef struct InterruptTableEntry {
    _Atomic(SystemInterrupt_t*) Descriptor;
    int                         Penalty;
    int                         Sharable;
    unsigned int                EnabledCount;
    _Atomic(int)                OneShot;
    _Atomic(uint32_t)           HoldState;
} InterruptTableEntry_t;

/**
 * The hold of a one-shot slot. The low 16 bits of HoldState hold one of these
 * values. For Held, the high 16 bits hold the generation of the reservation
 * that holds the line, which is the high 16 bits of its ID.
 */
enum __HoldState {
    __HoldIdle,
    __HoldRunning,
    __HoldHeld
};

#define __HOLD_STATE(kind, holder) (((uint32_t)HIWORD(holder) << 16U) | (uint32_t)(kind))
#define __HOLD_IDLE                __HOLD_STATE(__HoldIdle, 0)
#define __HOLD_RUNNING             __HOLD_STATE(__HoldRunning, 0)

#define __INTERRUPT_LEAF_ENTRIES 256U
#define __INTERRUPT_LEAF_COUNT   ((MAX_SUPPORTED_INTERRUPTS + __INTERRUPT_LEAF_ENTRIES - 1U) / __INTERRUPT_LEAF_ENTRIES)

/**
 * How cleanup knows that no interrupt still uses an old state
 *
 * Dispatch walks the handlers of a table slot without a lock. Code that disables
 * an entry or takes it out of the table must not unmap or free anything while a
 * walk can still use it. Each CPU therefore counts its own walks
 * (CpuInterruptWalks_t):
 *   Depth:    walks in progress. A handler that dispatches another interrupt
 *             (InterruptHandleDirect) makes it more than one.
 *   Finished: how often Depth went back to zero.
 *
 * Order of the steps:
 *   A walk adds to Depth, then loads table pointers and the Enabled flags.
 *   Cleanup stores its change (Enabled is cleared, or the entry leaves the
 *   table), then loads the counters.
 * All of these are sequentially consistent, so all CPUs see them in one order,
 * and at least one side sees the other. Either the walk sees the change and does
 * not use the old state, or cleanup sees the walk in Depth.
 *
 * A CPU is past a change once it was outside a walk at some time after the change.
 * Any later walk on that CPU sees the change. Two things show this, when they are
 * read after the change:
 *   - Depth is zero.
 *   - Finished differs from an earlier value that was also read after the change.
 *     A CPU adds to Finished after its Depth went to zero. An interrupt that
 *     comes between the two ends before the CPU goes on. So Depth is zero again
 *     at the moment Finished changes.
 * Each CPU has to be past the change once. The CPUs do not have to be outside a
 * walk at the same time, which a busy machine may never offer.
 *
 * A CPU that was not started yet has Depth zero and counts as past every change.
 * Its first walk comes later and sees the change. Cores join the list of the
 * machine during boot, before a second CPU runs, and never leave it.
 *
 * A CPU that was stopped for good (ProcessorHaltHandler) stays inside its last walk.
 * Its Depth never goes back to zero. It counts as past every change as well, because
 * it uses no entry after its handler has set CpuStateShutdown (__WaitForWalk).
 *
 * There are two users:
 *   - __SynchronizeInterrupts (lifecycle.c) waits for one CPU after the other. It
 *     must run outside interrupt context, or it waits for its own walk. Then it
 *     frees the entries that were retired before it looked at the first CPU.
 *   - InterruptReclaimRetired never waits. It looks at every CPU once, and leaves
 *     the retired entries alone when one of them is inside a walk. A stopped CPU
 *     is one of these, so the entries then wait for the next
 *     __SynchronizeInterrupts.
 */

// Shared state defined in table.c.
extern sparse_array_t        g_interruptTable;
extern Spinlock_t            g_interruptTableLock;
extern _Atomic(int)          g_retiredGroupEnabled;

// table.c
void                   InterruptReadEnter(void);
void                   InterruptReadExit(void);
void                   InterruptRetire(_In_ SystemInterrupt_t* entry);
uint64_t               InterruptGetLastRetired(void);
void                   InterruptReclaimRetiredUpTo(_In_ uint64_t lastNumber);
oserr_t                InterruptReserveTableEntry(_In_ uint32_t index,_Out_ InterruptTableEntry_t** slotOut);
InterruptTableEntry_t* InterruptGetLinkedTableEntry(_In_ uuid_t id);
SystemInterrupt_t*     InterruptFindLocked(_In_ uuid_t id, _Out_Opt_ InterruptTableEntry_t** slotOut);
void                   InterruptReleasePenaltyLocked(_In_ SystemInterrupt_t* entry);
oserr_t                InterruptReclaimRetired(void);
int                    InterruptGetPenalty(_In_ uint32_t tableIndex);
SystemInterrupt_t*     InterruptGet(_In_ uuid_t id);
void                   InterruptPut(_In_ SystemInterrupt_t* entry);

// select.c
oserr_t InterruptSelectRoute(_InOut_ InterruptDescriptor_t* descriptor, _In_ unsigned int flags,
                             _Out_ InterruptControllerResource_t* resource);

// lifecycle.c
oserr_t InterruptReleaseBoundResources(_In_ SystemInterrupt_t* entry);

// oneshot.c
irqstatus_t InterruptDefaultHandler(_In_ InterruptFunctionTable_t* table, _In_ void* context);
oserr_t     InterruptCheckOneShotLine(_In_ const InterruptControllerResource_t* routing, _In_ unsigned int flags);
uint32_t    InterruptWaitForDispatch(_In_ InterruptTableEntry_t* slot);
uint32_t    InterruptBeginHoldChange(_In_ InterruptTableEntry_t* slot);
void        InterruptEndHoldChange(_In_ InterruptTableEntry_t* slot, _In_ SystemInterrupt_t* entry,
                                   _In_ uint32_t previous, _In_ oserr_t status);
void        InterruptHandleOneShot(_In_ InterruptTableEntry_t* slot, _In_ SystemInterrupt_t* first);

// dispatch.c
SystemInterrupt_t* InterruptRunHandlers(_In_ SystemInterrupt_t* entry);

#endif //!__VALI_INTERRUPTS_CORE_INTERNAL_H__
