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
 * Interrupt reservation, binding, enable/disable, release, and reaping.
 */

#undef __MODULE
#define __MODULE "INIF"
//#define __TRACE

#include <arch/types.h>
#include <arch/thread.h>
#include <assert.h>
#include <component/cpu.h>
#include <debug.h>
#include <handles/global.h>
#include <heap.h>
#include <interrupts_controller/controller.h>
#include <interrupts/resources.h>
#include <machine.h>
#include <memoryspace.h>
#include <string.h>
#include "internal.h"

static _Atomic(uuid_t) g_nextInterruptId = 0;

static int
__MatchesMessageVector(
    _In_ const InterruptDescriptor_t* descriptor,
    _In_ unsigned int                 flags,
    _In_ uint32_t                     index)
{
    if (flags & INTERRUPT_VECTOR) {
        for (int i = 0; i < INTERRUPT_MAXVECTORS; i++) {
            if (descriptor->Vectors[i] == INTERRUPT_NONE) {
                break;
            }
            if ((uint32_t)descriptor->Vectors[i] == index) {
                return 1;
            }
        }
        return 0;
    }
    return descriptor->Line == INTERRUPT_NONE || (uint32_t)descriptor->Line == index;
}

static oserr_t
__ReserveInterrupt(
    _InOut_ InterruptDescriptor_t*       descriptor,
    _In_    unsigned int                 flags,
    _In_    SystemInterruptController_t* controller,
    _In_    uint32_t                     ordinal,
    _Out_   uuid_t*                      idOut)
{
    SystemInterrupt_t*     entry;
    InterruptTableEntry_t* slot;
    uint32_t               index;
    oserr_t                status;
    oserr_t                releaseStatus;

    TRACE("__ReserveInterrupt(line=%d, flags=0x%x, controller=%p, ordinal=%u)",
          descriptor->Line, flags, controller, ordinal);
    // Free retired entries before reserving another interrupt. Do not wait for
    // running handlers here, as a reservation may run where waiting is wrong.
    // If the reclaim backs off, the slot check below decides on its own.
    status = InterruptReclaimRetired();
    if (status != OS_EOK) {
        TRACE("__ReserveInterrupt: a handler is running, retired entries are kept");
    }

    entry = kmalloc(sizeof(SystemInterrupt_t));
    if (entry == NULL) {
        ERROR("__ReserveInterrupt: descriptor allocation failed");
        return OS_EOOM;
    }

    memset(entry, 0, sizeof(SystemInterrupt_t));
    
    if (controller != NULL) {
        status = InterruptControllerAllocateMessage(controller, ordinal, flags, &entry->Routing);
    } else {
        status = InterruptSelectRoute(descriptor, flags, &entry->Routing);
    }
    if (status != OS_EOK) {
        kfree(entry);
        return status;
    }
    
    // Check the index and make sure its table entry exists before taking the
    // lock, as its leaf may have to be allocated. A new leaf stays even if
    // this call fails.
    index = entry->Routing.TableIndex;
    status = InterruptReserveTableEntry(index, &slot);
    if (status != OS_EOK) {
        goto rollback;
    }
    
    if (controller != NULL && !__MatchesMessageVector(descriptor, flags, index)) {
        TRACE("__ReserveInterrupt: table index %u does not match the requested vectors", index);
        status = OS_EBUSY;
        goto rollback;
    }

    if (flags & INTERRUPT_ONESHOT) {
        status = InterruptCheckOneShotLine(&entry->Routing, flags);
        if (status != OS_EOK) {
            goto rollback;
        }
    }
    
    atomic_init(&entry->References, 0);
    atomic_init(&entry->Enabled, 0);
    atomic_init(&entry->Link, NULL);
    entry->Id = (atomic_fetch_add(&g_nextInterruptId, 1) << 16U) | index;
    entry->Owner = (flags & INTERRUPT_KERNEL) ? UUID_INVALID : InterruptCurrentOwner();
    entry->Flags = flags;
    entry->Context = descriptor->Context;

    SpinlockAcquireIrq(&g_interruptTableLock);
    
    // Retired handlers may still be running. Keep their reservation counted
    // until they finish, so another caller cannot reserve the line exclusively.
    if (slot->Penalty > 0 && ((flags & INTERRUPT_EXCLUSIVE) || !slot->Sharable)) {
        SpinlockReleaseIrq(&g_interruptTableLock);
        TRACE("__ReserveInterrupt: table index %u is already claimed", index);
        status = OS_EBUSY;
        goto rollback;
    }

    // Every user of a one-shot line must agree on it (O5), as dispatch masks
    // the line for all of them.
    if (slot->Penalty > 0 && atomic_load(&slot->OneShot) != !!(flags & INTERRUPT_ONESHOT)) {
        SpinlockReleaseIrq(&g_interruptTableLock);
        TRACE("__ReserveInterrupt: table index %u is reserved with another one-shot choice", index);
        status = OS_EBUSY;
        goto rollback;
    }
    
    if (slot->Penalty == 0) {
        slot->Sharable = !(flags & INTERRUPT_EXCLUSIVE);
        atomic_store(&slot->OneShot, !!(flags & INTERRUPT_ONESHOT));
    }
    slot->Penalty++;
    
    entry->HasPenalty = 1;
    atomic_store(&entry->Link, atomic_load(&slot->Descriptor));
    atomic_store(&slot->Descriptor, entry);
    
    // Store the ID before releasing the table lock.
    *idOut = entry->Id;
    SpinlockReleaseIrq(&g_interruptTableLock);

    if (controller != NULL) {
        descriptor->Line = entry->Routing.Line;
        descriptor->MsiAddress = entry->Routing.Message.Address;
        descriptor->MsiValue = entry->Routing.Message.Data;
    }
    TRACE("__ReserveInterrupt: reserved id %u, index %u, owner %u", *idOut, index, entry->Owner);
    return OS_EOK;

rollback:
    // No handler or device has received this resource yet. The platform must
    // release it if another caller reserves the handler-table slot first.
    releaseStatus = InterruptControllerRelease(&entry->Routing, 0);
    if (releaseStatus != OS_EOK) {
        ERROR("__ReserveInterrupt: InterruptControllerRelease index %u failed during rollback: %u",
              index, releaseStatus);
    }
    assert(releaseStatus == OS_EOK);
    (void)releaseStatus;
    kfree(entry);
    return status;
}

oserr_t
InterruptReleaseBoundResources(
    _In_ SystemInterrupt_t* entry)
{
    // Releases what InterruptBind took for a reservation. A driver's handler has
    // its one-page code window and its resources mapped. The default handler of a
    // one-shot line is kernel code, which is mapped in every address space and
    // must never be unmapped, so only its event reference is dropped.
    if (entry->HandlerKind == InterruptHandlerDefault) {
        InterruptReleaseEvent(&entry->KernelResources);
        entry->KernelResources.Handler = NULL;
        return OS_EOK;
    }
    return InterruptReleaseResources(entry->Id, &entry->KernelResources);
}

oserr_t
InterruptReserveMessageController(
    _In_  SystemInterruptController_t* controller,
    _In_  uint32_t                     ordinal,
    _In_  unsigned int                 flags,
    _Out_ uuid_t*                      idOut,
    _Out_ InterruptMessage_t*          messageOut)
{
    InterruptDescriptor_t descriptor = { 0 };
    oserr_t               status;

    TRACE("InterruptReserveMessageController(controller=%p, ordinal=%u, flags=0x%x)",
          controller, ordinal, flags);
    if (controller == NULL || idOut == NULL || messageOut == NULL) {
        WARNING("InterruptReserveMessageController: missing controller, reservation or message output");
        return OS_EINVALPARAMS;
    }

    *idOut = UUID_INVALID;
    if (flags & (INTERRUPT_SOFT | INTERRUPT_VECTOR)) {
        WARNING("InterruptReserveMessageController: incompatible flags 0x%x", flags);
        return OS_EINVALPARAMS;
    }

    descriptor.Line = INTERRUPT_NONE;
    descriptor.Pin = INTERRUPT_NONE;
    flags |= INTERRUPT_MSI | INTERRUPT_EXCLUSIVE;
    status = __ReserveInterrupt(&descriptor, flags, controller, ordinal, idOut);
    if (status != OS_EOK) {
        return status;
    }
    messageOut->Address = descriptor.MsiAddress;
    messageOut->Data = (uint32_t)descriptor.MsiValue;
    return OS_EOK;
}

oserr_t
InterruptReserve(
    _InOut_ InterruptDescriptor_t* descriptor,
    _In_    unsigned int           flags,
    _Out_   uuid_t*                idOut)
{
    SystemInterruptController_t* controller;
    uint32_t                     ordinal;
    uint32_t                     capacity;
    oserr_t                      status;

    TRACE("InterruptReserve(descriptor=%p, flags=0x%x)", descriptor, flags);
    if (descriptor == NULL || idOut == NULL) {
        WARNING("InterruptReserve: missing descriptor or output");
        return OS_EINVALPARAMS;
    }
    
    *idOut = UUID_INVALID;
    if (!(flags & INTERRUPT_MSI)) {
        return __ReserveInterrupt(descriptor, flags, NULL, 0, idOut);
    }
    if (flags & INTERRUPT_SOFT) {
        WARNING("InterruptReserve: MSI cannot use software interrupt flags 0x%x", flags);
        return OS_EINVALPARAMS;
    }

    status = InterruptMessageControllerLookup(UUID_INVALID, !!(flags & INTERRUPT_KERNEL), &controller);
    if (status != OS_EOK) {
        return status;
    }
    
    capacity = InterruptMessageControllerCapacity(controller);
    if (capacity == 0) {
        TRACE("InterruptReserve: controller %u has no message vectors", controller->Id);
        return OS_ENOTSUPPORTED;
    }
    
    flags |= INTERRUPT_EXCLUSIVE;
    for (ordinal = 0; ordinal < capacity; ordinal++) {
        status = __ReserveInterrupt(descriptor, flags, controller, ordinal, idOut);
        if (status != OS_EBUSY) {
            return status;
        }
    }
    TRACE("InterruptReserve: all %u message vectors are unavailable", capacity);
    return OS_EBUSY;
}

// Start one update and keep the entry allocated while the table lock is released.
// Reap means the kernel cleans up after a process that ended
// (InterruptReleaseProcess). It is the same flag in __ReleaseInterrupt and
// InterruptDetachBusHandler. A reap skips the check that the caller holds the
// reservation, as the janitor thread runs in no process.
static oserr_t
__BeginInterruptUpdate(
    _In_  uuid_t              id,
    _In_  int                 reap,
    _Out_ SystemInterrupt_t** entryOut)
{
    SystemInterrupt_t* entry;

    if (id == UUID_INVALID || LOWORD(id) >= MAX_SUPPORTED_INTERRUPTS) {
        WARNING("__BeginInterruptUpdate: invalid interrupt id %u", id);
        return OS_EINVALPARAMS;
    }

    SpinlockAcquireIrq(&g_interruptTableLock);
    entry = InterruptFindLocked(id, NULL);

    // Ordinary process callers can change only their own reservation. Report
    // another owner's entry as absent, just like an unknown handle.
    if (entry == NULL || (!reap && !(entry->Flags & INTERRUPT_KERNEL) &&
                         entry->Owner != InterruptCurrentOwner())) {
        SpinlockReleaseIrq(&g_interruptTableLock);
        TRACE("__BeginInterruptUpdate: id %u not found for the current owner", id);
        return OS_ENOENT;
    }

    // Only one update may run at a time.
    if (entry->Updating) {
        SpinlockReleaseIrq(&g_interruptTableLock);
        TRACE("__BeginInterruptUpdate: id %u is already being updated", id);
        return OS_EBUSY;
    }
    
    // Updating blocks other changes. References keeps the entry allocated while
    // we release the lock to map resources or wait for handlers.
    entry->Updating = 1;
    atomic_fetch_add(&entry->References, 1);
    SpinlockReleaseIrq(&g_interruptTableLock);
    
    *entryOut = entry;
    return OS_EOK;
}

// End the update and release the interrupt reference.
static void
__EndInterruptUpdate(
    _In_ SystemInterrupt_t* entry)
{
    SpinlockAcquireIrq(&g_interruptTableLock);
    entry->Updating = 0;
    SpinlockReleaseIrq(&g_interruptTableLock);
    
    InterruptPut(entry);
}

// Waits until one CPU was outside a table walk after this call began. Returns at
// once when it is outside one now, else when its current walk is over or when the
// CPU was stopped for good inside it.
static void
__WaitForWalk(
    _In_ SystemCpuCore_t* core)
{
    CpuInterruptWalks_t* walks = CpuCoreInterruptWalks(core);

    // Read Finished before Depth. If Depth then shows a walk, the end of that walk
    // is still to come and will change Finished. The other way round, the walk could
    // end between the two reads, and the wait would go on to the end of the next one.
    // Finished may wrap. Equal values only make this wait longer, so even a full
    // round between two looks can't end the wait too early.
    unsigned int finished = atomic_load(&walks->Finished);

    // The walk of a CPU that was stopped for good never ends, so don't wait for it.
    // This is safe, as such a CPU uses no entry any more:
    // - ProcessorHaltHandler sets CpuStateShutdown inside the walk, before it halts.
    // - It never returns, so the walk does not go on to another entry.
    // - Interrupts are off in the handler, so the CPU begins no other walk. Only a
    //   build with VALI_ENABLE_NESTED_IRQS (off by default) has them on until the halt.
    // Look at the state each time, as the CPU can be stopped while we wait for it.
    //
    // The state is a plain volatile field and needs no order with the change of the
    // caller. An old value only means one more look. But it must be read after Depth.
    // A CPU that was not started yet has the same state, and stores CpuStateRunning
    // before its first walk. When Depth shows a walk, the atomic read of Depth makes
    // sure that the state read after it is not the one from before the start.
    while (atomic_load(&walks->Depth) != 0 && atomic_load(&walks->Finished) == finished &&
           CpuCoreState(core) != CpuStateShutdown) {
        ArchThreadYield();
    }
}

// Waits until no CPU runs a device handler or bus handler that began before this
// call, then reclaims the entries that were retired before it. Stop new calls to
// the affected handler before calling this. Must be called outside interrupt
// context to avoid waiting for ourselves.
static void
__SynchronizeInterrupts(void)
{
    SystemCpuCore_t* core;
    uint64_t         lastRetired;

    // Read the number before looking at any CPU. All entries up to it have left
    // the table, so a CPU that is past this point can't use them any more. No
    // other check is needed before they are freed.
    lastRetired = InterruptGetLastRetired();

    // Each CPU has to be outside a walk once after the change of the caller, at any
    // time (internal.h). So take them one after the other. A CPU that was waited for
    // may be in a new walk by now, but that walk sees the change.
    for (core = GetMachine()->Processor.Cores; core != NULL; core = CpuCoreNext(core)) {
        __WaitForWalk(core);
    }
    InterruptReclaimRetiredUpTo(lastRetired);
}

// Stores what dispatch calls for an entry, or NULL for both when its handler is
// removed. Dispatch reads the two fields without the table lock, so they may
// only change while no table walk can read them:
// - The caller holds the update of the entry, and Enabled is clear. Nobody else
//   can set Enabled before the update ends, and dispatch skips the entry.
// - A walk that saw Enabled set earlier is over. Every disable waits for the walks
//   that began before it (__SynchronizeInterrupts), and unbind and release wait
//   again first.
// The order of the two stores is therefore free. A later enable stores Enabled
// after them, and dispatch loads Enabled before it reads them. Both are
// sequentially consistent, so a walk that sees Enabled set also sees both fields.
static void
__SetDispatchHandler(
    _In_     SystemInterrupt_t* entry,
    _In_Opt_ InterruptHandler_t handler,
    _In_Opt_ void*              context)
{
    entry->DispatchHandler = handler;
    entry->DispatchContext = context;
}

// Checks a binding without a handler, which asks for the kernel's default
// handler (O3), and takes the reference of its event. Allowed only for a user
// reservation with INTERRUPT_ONESHOT and INTERRUPT_EXCLUSIVE. The exclusive
// flag keeps the slot to this one reservation, as the default handler answers
// handled for every delivery and would starve the handlers behind it. The
// event is the only way the driver learns of a delivery. No code of the
// driver runs, so no I/O or memory resource may be given.
static oserr_t
__BindDefaultHandler(
    _In_  SystemInterrupt_t*        entry,
    _In_  InterruptResourceTable_t* resources,
    _Out_ InterruptResourceTable_t* mapped)
{
    oserr_t status;

    if ((entry->Flags & INTERRUPT_KERNEL) || !(entry->Flags & INTERRUPT_ONESHOT)) {
        WARNING("InterruptBind: id %u has no handler and is not a one-shot user reservation", entry->Id);
        return OS_EINVALPARAMS;
    }

    if (!(entry->Flags & INTERRUPT_EXCLUSIVE)) {
        WARNING("InterruptBind: id %u has no handler and is not exclusive", entry->Id);
        return OS_EINVALPARAMS;
    }

    if (resources->HandleResource == UUID_INVALID) {
        WARNING("InterruptBind: id %u has no handler and no event", entry->Id);
        return OS_EINVALPARAMS;
    }

    for (unsigned int i = 0; i < INTERRUPT_MAX_IO_RESOURCES; i++) {
        if (resources->IoResources[i] != NULL) {
            WARNING("InterruptBind: id %u has no handler but I/O resource %u", entry->Id, i);
            return OS_EINVALPARAMS;
        }
    }

    for (unsigned int i = 0; i < INTERRUPT_MAX_MEMORY_RESOURCES; i++) {
        if (resources->MemoryResources[i].Address != 0 || resources->MemoryResources[i].Length != 0 ||
            resources->MemoryResources[i].Flags != 0) {
            WARNING("InterruptBind: id %u has no handler but memory resource %u", entry->Id, i);
            return OS_EINVALPARAMS;
        }
    }

    // Validate access while the driver is current, as InterruptResolveResources
    // does. The reference keeps the event alive until the unbind.
    status = AcquireHandleReference(resources->HandleResource, HandleTypeUserEvent, NULL);
    if (status != OS_EOK) {
        WARNING("InterruptBind: id %u can't use event %u: %u", entry->Id, resources->HandleResource, status);
        return status;
    }
    mapped->HandleResource = resources->HandleResource;
    mapped->Handler = InterruptDefaultHandler;
    return OS_EOK;
}

// Bind resources to a reserved interrupt vector.
oserr_t
InterruptBind(
    _In_     uuid_t                      id,
    _In_     InterruptResourceTable_t*   resources,
    _In_Opt_ struct InterruptBusHandler* busHandler)
{
    InterruptResourceTable_t mapped = { 0 };
    InterruptHandlerKind_t   handlerKind = InterruptHandlerDriver;
    SystemInterrupt_t*       entry;
    oserr_t                  status;

    TRACE("InterruptBind(id=%u, resources=%p, busHandler=%p)", id, resources, busHandler);
    if (InterruptGetActiveStatus()) {
        WARNING("InterruptBind: id %u cannot bind in interrupt context", id);
        return OS_EINVALPARAMS;
    }

    // A process can call the syscall directly, so validate resources here even
    // when libddk has already checked them. A missing handler asks for the
    // default handler, whose rules depend on the reservation and are checked
    // once it is found.
    if (resources == NULL || resources->Handler != NULL) {
        status = InterruptValidateResources(resources);
        if (status != OS_EOK) {
            return status;
        }
    }
    
    // Prevent a concurrent enable or release while resources are being mapped.
    status = __BeginInterruptUpdate(id, 0, &entry);
    if (status != OS_EOK) {
        return status;
    }
    
    if (entry->BindingState != InterruptBindingUnbound || atomic_load(&entry->Enabled) ||
        entry->SlotState == InterruptControllerSlotReleased) {
        WARNING("InterruptBind: id %u is already bound, enabled or permanently retired", id);
        __EndInterruptUpdate(entry);
        return OS_EBUSY;
    }
    
    // Kernel handlers receive their context, not the resource table, so they
    // cannot use an event handle.
    if ((entry->Flags & INTERRUPT_KERNEL) && resources->HandleResource != UUID_INVALID) {
        WARNING("InterruptBind: id %u is a kernel handler and cannot use an event handle", id);
        __EndInterruptUpdate(entry);
        return OS_EINVALPARAMS;
    }

    if (resources->Handler == NULL) {
        status = __BindDefaultHandler(entry, resources, &mapped);
        if (status != OS_EOK) {
            __EndInterruptUpdate(entry);
            return status;
        }
        handlerKind = InterruptHandlerDefault;
    } else if (!(entry->Flags & INTERRUPT_KERNEL)) {
        status = InterruptResolveResources(id, resources, &mapped);
        if (status != OS_EOK) {
            ERROR("InterruptBind: InterruptResolveResources id %u failed: %u", id, status);
            if (mapped.Handler != NULL) {
                // Mark the remaining mappings for cleanup so InterruptUnbind can
                // retry release and enabling stays blocked.
                entry->KernelResources = mapped;
                entry->BindingState = InterruptBindingCleanupPending;
                WARNING("InterruptBind: id %u retains mappings for cleanup retry", id);
            }
            
            __EndInterruptUpdate(entry);
            return status;
        }
    }
    
    // A user handler gets the kernel's copy of the resource table, which is the
    // one inside the entry. The copy on this stack is gone when we return.
    entry->KernelResources = mapped;
    if (entry->Flags & INTERRUPT_KERNEL) {
        __SetDispatchHandler(entry, resources->Handler, entry->Context);
    } else {
        __SetDispatchHandler(entry, mapped.Handler, &entry->KernelResources);
    }
    entry->HandlerKind = handlerKind;
    entry->BusHandler = busHandler;
    entry->BindingState = InterruptBindingBound;

    // Record the whole handler and the bus handler before ending the update.
    // Delivery stays disabled until the caller enables the interrupt.
    __EndInterruptUpdate(entry);
    return OS_EOK;
}

static oserr_t
__ChangeEnabledLocked(
    _In_ InterruptTableEntry_t* slot,
    _In_ SystemInterrupt_t*     entry,
    _In_ int                    enable)
{
    oserr_t status;

    if (enable) {
        if (entry->BindingState != InterruptBindingBound ||
            entry->SlotState == InterruptControllerSlotReleased) {
            WARNING("__ChangeEnabledLocked: id %u is unbound, awaiting cleanup or permanently retired",
                    entry->Id);
            return OS_EINVALPARAMS;
        }

        // Set Enabled before starting hardware delivery, as an interrupt may
        // arrive immediately. Start a shared line when its first handler is
        // enabled, and stop it only when its last handler is disabled.
        atomic_store(&entry->Enabled, 1);
        if (slot->EnabledCount == 0) {
            status = InterruptControllerSetEnabled(&entry->Routing, 1);
            if (status != OS_EOK) {
                ERROR("__ChangeEnabledLocked: InterruptControllerSetEnabled id %u, enable 1 failed: %u",
                      entry->Id, status);
                atomic_store(&entry->Enabled, 0);
                return status;
            }
        }
        slot->EnabledCount++;
    } else {
        if (slot->EnabledCount == 1) {
            status = InterruptControllerSetEnabled(&entry->Routing, 0);
            if (status != OS_EOK) {
                ERROR("__ChangeEnabledLocked: InterruptControllerSetEnabled id %u, enable 0 failed: %u",
                      entry->Id, status);
                return status;
            }
        }
        atomic_store(&entry->Enabled, 0);
        slot->EnabledCount--;
    }
    return OS_EOK;
}

static oserr_t
__SetInterruptEnabledLocked(
    _In_ SystemInterrupt_t* entry,
    _In_ int                enable)
{
    InterruptTableEntry_t* slot;
    uint32_t               holdState;
    oserr_t                status;

    if (atomic_load(&entry->Enabled) == enable) {
        return OS_EOK;
    }

    slot = InterruptGetLinkedTableEntry(entry->Id);
    if (slot == NULL) {
        return OS_EUNKNOWN;
    }

    if (!atomic_load(&slot->OneShot)) {
        return __ChangeEnabledLocked(slot, entry, enable);
    }

    // A one-shot slot changes its line and EnabledCount only while no dispatch
    // runs on it, and ends the hold of an entry that is disabled.
    holdState = InterruptBeginHoldChange(slot);
    status = __ChangeEnabledLocked(slot, entry, enable);
    InterruptEndHoldChange(slot, entry, holdState, status);
    return status;
}

oserr_t
InterruptSetEnabled(
    _In_ uuid_t id,
    _In_ int    enable)
{
    SystemInterrupt_t* entry;
    oserr_t            status;

    TRACE("InterruptSetEnabled(id=%u, enable=%d)", id, enable);
    if ((enable != 0 && enable != 1) || InterruptGetActiveStatus()) {
        WARNING("InterruptSetEnabled: id %u has invalid enable %d or interrupt context", id, enable);
        return OS_EINVALPARAMS;
    }
    
    // Prevent other updates while changing the interrupt state.
    status = __BeginInterruptUpdate(id, 0, &entry);
    if (status != OS_EOK) {
        return status;
    }
    
    // Update the line state under the table lock.
    SpinlockAcquireIrq(&g_interruptTableLock);
    status = __SetInterruptEnabledLocked(entry, enable);
    SpinlockReleaseIrq(&g_interruptTableLock);
    if (!enable || status != OS_EOK) {
        // Clearing Enabled stops new calls but does not finish a call already
        // running on another CPU. Wait before the caller can clean up resources.
        __SynchronizeInterrupts();
    }
    
    __EndInterruptUpdate(entry);
    return status;
}

// Unbind resources while keeping the interrupt reserved.
oserr_t
InterruptUnbind(
    _In_ uuid_t id)
{
    SystemInterrupt_t* entry;
    oserr_t            status;

    TRACE("InterruptUnbind(id=%u)", id);
    if (InterruptGetActiveStatus()) {
        WARNING("InterruptUnbind: id %u cannot unbind in interrupt context", id);
        return OS_EINVALPARAMS;
    }

    status = __BeginInterruptUpdate(id, 0, &entry);
    if (status != OS_EOK) {
        return status;
    }
    
    if (atomic_load(&entry->Enabled)) {
        WARNING("InterruptUnbind: id %u is still enabled", id);
        __EndInterruptUpdate(entry);
        return OS_EBUSY;
    }
    
    // The group may share a bus handler with other vectors. Wait for this entry's
    // device handler and bus handler before clearing pointers or mappings.
    // Clear the pointers of dispatch first, so none of them names a mapping that
    // is gone, also when the cleanup below fails halfway.
    __SynchronizeInterrupts();
    __SetDispatchHandler(entry, NULL, NULL);
    if (entry->BindingState != InterruptBindingUnbound) {
        // A failed unmap can leave only part of the table valid. Allow cleanup
        // retries, but prevent enabling until all mappings have been released.
        entry->BindingState = InterruptBindingCleanupPending;
        status = InterruptReleaseBoundResources(entry);
        if (status != OS_EOK) {
            ERROR("InterruptUnbind: InterruptReleaseResources id %u failed, cleanup remains retryable: %u",
                  id, status);
            __EndInterruptUpdate(entry);
            return status;
        }
    }

    memset(&entry->KernelResources, 0, sizeof(entry->KernelResources));
    entry->HandlerKind = InterruptHandlerDriver;
    
    // The group keeps its bus handler reference after this pointer is cleared.
    // A later bind may use the same bus handler.
    entry->BusHandler = NULL;
    entry->BindingState = InterruptBindingUnbound;
    __EndInterruptUpdate(entry);
    return OS_EOK;
}

uuid_t
InterruptRegister(
    _In_ InterruptDescriptor_t* descriptor,
    _In_ unsigned int           flags)
{
    uuid_t  id;
    oserr_t status;
    oserr_t cleanupStatus;

    TRACE("InterruptRegister(descriptor=%p, flags=0x%x)", descriptor, flags);
    status = InterruptReserve(descriptor, flags, &id);
    if (status != OS_EOK) {
        ERROR("InterruptRegister: InterruptReserve failed: %u", status);
        return UUID_INVALID;
    }
    
    status = InterruptBind(id, &descriptor->ResourceTable, NULL);
    if (status != OS_EOK) {
        ERROR("InterruptRegister: InterruptBind id %u failed: %u", id, status);
        goto error;
    }

    status = InterruptSetEnabled(id, 1);
    if (status != OS_EOK) {
        ERROR("InterruptRegister: InterruptSetEnabled id %u failed: %u", id, status);
        goto error;
    }
    return id;

error:
    cleanupStatus = InterruptUnregister(id);
    if (cleanupStatus != OS_EOK) {
        ERROR("InterruptRegister: InterruptUnregister id %u failed during rollback: %u", id, cleanupStatus);
    }
    return UUID_INVALID;
}

/**
 * @brief Release one reservation while other enabled handlers keep running.
 * The removed entry goes on the retired list. A call outside interrupt context
 * waits until a reclaim has run, so on return the slot's penalty is released
 * and the entry is freed. An entry that still has InterruptGet references is
 * freed by a reclaim after its last InterruptPut. A kernel source that
 * releases itself from its own handler cannot wait. Its entry and penalty
 * stay until a later reclaim.
 * A reap (see __BeginInterruptUpdate) may also release a bound or enabled
 * reservation, and removes the bindings itself.
 */
static oserr_t
__ReleaseInterrupt(
    _In_ uuid_t id,
    _In_ int    retire,
    _In_ int    reap)
{
    SystemInterrupt_t*     entry;
    SystemInterrupt_t*     previous = NULL;
    SystemInterrupt_t*     iterator;
    InterruptTableEntry_t* slot;
    oserr_t                status;

    TRACE("InterruptRelease(id=%u, retire=%d)", id, retire);
    status = __BeginInterruptUpdate(id, reap, &entry);
    if (status != OS_EOK) {
        return status;
    }

    if (retire) {
        if (!(entry->Flags & INTERRUPT_MSI)) {
            WARNING("InterruptRelease: id %u cannot retire a non-message reservation", id);
            __EndInterruptUpdate(entry);
            return OS_EINVALPARAMS;
        }

        // A live owner must stop and unbind before retiring its message. When
        // the kernel cleans up after a process that ended, this function does
        // those steps itself.
        if (!reap && (entry->BindingState != InterruptBindingUnbound || atomic_load(&entry->Enabled))) {
            WARNING("InterruptRelease: id %u cannot retire a bound or enabled reservation", id);
            __EndInterruptUpdate(entry);
            return OS_EINVALPARAMS;
        }
    }

    if (InterruptGetActiveStatus() && !(entry->Flags & INTERRUPT_KERNEL)) {
        // User mappings require ordinary execution context for cleanup. Kernel
        // sources can still retire themselves from their own interrupt handler.
        WARNING("InterruptRelease: id %u cannot release user mappings in interrupt context", id);
        __EndInterruptUpdate(entry);
        return OS_EBUSY;
    }
    
    SpinlockAcquireIrq(&g_interruptTableLock);
    status = __SetInterruptEnabledLocked(entry, 0);
    if (status != OS_EOK) {
        SpinlockReleaseIrq(&g_interruptTableLock);
        ERROR("InterruptRelease: disabling id %u failed: %u", id, status);
        __EndInterruptUpdate(entry);
        return status;
    }
    SpinlockReleaseIrq(&g_interruptTableLock);
    
    if (entry->BindingState != InterruptBindingUnbound && !(entry->Flags & INTERRUPT_KERNEL)) {
        // Keep the disabled reservation until cleanup succeeds. A
        // failed unmap must not turn into an orphaned allocation or mapping.
        // A kernel handler has no mappings. Its pointers stay in the entry, which
        // is disabled here and leaves the table below.
        __SynchronizeInterrupts();
        __SetDispatchHandler(entry, NULL, NULL);
        entry->BindingState = InterruptBindingCleanupPending;

        status = InterruptReleaseBoundResources(entry);
        if (status != OS_EOK) {
            ERROR("InterruptRelease: InterruptReleaseResources id %u failed, reservation retained: %u", id, status);
            __EndInterruptUpdate(entry);
            return status;
        }
        entry->HandlerKind = InterruptHandlerDriver;
        entry->BusHandler = NULL;
        entry->BindingState = InterruptBindingUnbound;
    }
    
    if (!InterruptGetActiveStatus()) {
        __SynchronizeInterrupts();
    }

    if (entry->SlotState == InterruptControllerSlotActive) {
        status = InterruptControllerRelease(&entry->Routing, retire);
        if (status != OS_EOK) {
            ERROR("InterruptRelease: InterruptControllerRelease id %u failed, reservation retained: %u", id, status);
            __EndInterruptUpdate(entry);
            return status;
        }
        entry->SlotState = InterruptControllerSlotReleased;
    }
    
    if (retire) {
        // Keep this slot disabled and unavailable for reuse so late messages
        // cannot reach a different handler. Replace the pointer into the group
        // with a permanent disabled flag before the group itself can be freed.
        entry->GroupEnabled = &g_retiredGroupEnabled;
        TRACE("InterruptRelease: id %u permanently retired", id);
        __EndInterruptUpdate(entry);
        return OS_EOK;
    }

    SpinlockAcquireIrq(&g_interruptTableLock);
    slot = InterruptGetLinkedTableEntry(id);
    if (slot == NULL) {
        SpinlockReleaseIrq(&g_interruptTableLock);
        __EndInterruptUpdate(entry);
        return OS_EUNKNOWN;
    }

    iterator = atomic_load(&slot->Descriptor);
    while (iterator != entry) {
        previous = iterator;
        iterator = atomic_load(&iterator->Link);
    }
    
    if (previous == NULL) {
        atomic_store(&slot->Descriptor, atomic_load(&entry->Link));
    } else {
        atomic_store(&previous->Link, atomic_load(&entry->Link));
    }
    
    // A table walk may have loaded the old link before removal. Wait for those
    // walks to finish before freeing the entry.
    InterruptRetire(entry);
    SpinlockReleaseIrq(&g_interruptTableLock);
    
    InterruptPut(entry);
    if (!InterruptGetActiveStatus()) {
        __SynchronizeInterrupts();
    }
    TRACE("InterruptRelease: id %u released", id);
    return OS_EOK;
}

oserr_t
InterruptRelease(
    _In_ uuid_t id,
    _In_ int    retire)
{
    return __ReleaseInterrupt(id, retire, 0);
}

oserr_t
InterruptReap(
    _In_ uuid_t id,
    _In_ int    retire)
{
    // Use the normal release order to disable, wait for handlers, and clean up.
    // Only InterruptReleaseProcess reaps, while the process's pages still exist.
    return __ReleaseInterrupt(id, retire, 1);
}

oserr_t
InterruptDetachBusHandler(
    _In_  uuid_t id,
    _Out_ int*   detachedOut)
{
    SystemInterrupt_t* entry;
    oserr_t            status;

    TRACE("InterruptDetachBusHandler(id=%u)", id);
    *detachedOut = 0;
    if (InterruptGetActiveStatus()) {
        WARNING("InterruptDetachBusHandler: id %u cannot detach in interrupt context", id);
        return OS_EINVALPARAMS;
    }

    // The bus process has ended, so this is a reap: the caller is the kernel
    // and not the process that holds the reservation.
    status = __BeginInterruptUpdate(id, 1, &entry);
    if (status != OS_EOK) {
        return status;
    }

    // Stop hardware delivery, so a level line without a running handler
    // cannot fire again and again.
    SpinlockAcquireIrq(&g_interruptTableLock);
    status = __SetInterruptEnabledLocked(entry, 0);
    SpinlockReleaseIrq(&g_interruptTableLock);

    // Wait even if the controller refused. The caller has closed the group's
    // shared enable flag, so no new call starts, and after this wait no CPU
    // runs the bus handler any more.
    __SynchronizeInterrupts();
    entry->BusHandler = NULL;
    *detachedOut = 1;
    __EndInterruptUpdate(entry);
    return status;
}

oserr_t
InterruptUnregister(
    _In_ uuid_t id)
{
    return InterruptRelease(id, 0);
}

oserr_t
InterruptAttachGroupFlag(
    _In_     uuid_t        id,
    _In_Opt_ _Atomic(int)* groupEnabled)
{
    SystemInterrupt_t* entry = InterruptGet(id);

    if (entry == NULL) {
        return OS_ENOENT;
    }
    entry->GroupEnabled = groupEnabled;
    InterruptPut(entry);
    return OS_EOK;
}

oserr_t
InterruptCheckBound(
    _In_ uuid_t id)
{
    SystemInterrupt_t* entry = InterruptGet(id);
    oserr_t            status = OS_EOK;

    if (entry == NULL) {
        return OS_ENOENT;
    }
    if (entry->BindingState != InterruptBindingBound) {
        status = OS_EINVALPARAMS;
    }
    InterruptPut(entry);
    return status;
}

oserr_t
InterruptCheckUnbound(
    _In_ uuid_t id)
{
    SystemInterrupt_t* entry = InterruptGet(id);
    oserr_t            status = OS_EOK;

    if (entry == NULL) {
        return OS_ENOENT;
    }
    if (entry->BindingState != InterruptBindingUnbound) {
        status = OS_EBUSY;
    }
    InterruptPut(entry);
    return status;
}
