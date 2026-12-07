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
 * Reserve, bind, and release interrupt vectors as a group.
 */

#include <os/types/interrupt_controller.h>
#include <os/types/interrupt_group.h>
#include <os/types/interrupt_bus.h>
#include <string.h>

#include <interrupts/group.h>
#include <interrupts/interrupts.h>
#include <interrupts/chain.h>
#include <component/ic.h>
#include <heap.h>
#include <handles/global.h>
#include <memoryspace.h>
#include <spinlock.h>
#include <debug.h>

#define INTERRUPT_GROUP_LIMIT INTERRUPT_BUS_MAX_VECTORS
_Static_assert(MAX_SUPPORTED_INTERRUPTS <= INTERRUPT_GROUP_TAG,
    "Interrupt table indices must fit in descriptor IDs and stay below the group tag");

/**
 * @brief A reserved interrupt and the address/data the device writes to signal it.
 * BusHandlerHandle identifies the callback when a bus retries an attachment.
 * BusHandler holds the group's reference, so dispatch can call it without a lookup.
 */
struct __InterruptGroupVector {
    uuid_t                      Id;
    InterruptMessage_t          Message;
    uuid_t                      BusHandlerHandle;
    struct InterruptBusHandler* BusHandler;
};

/**
 * @brief The bus and device attached to this group. Closed prevents
 * a delayed attachment request from reopening a group that is being removed.
 */
struct __InterruptBusLease {
    uuid_t BusID;
    uuid_t DeviceID;
    int    Closed;
};

/**
 * @brief A process's interrupt reservations and optional bus callbacks.
 * Updating permits only one group operation at a time, even while the lock is
 * released. Unbinding remembers incomplete cleanup. Enabled is shared by all
 * vectors so handlers start only after the entire group is ready. EverEnabled
 * records whether late device messages might still target these reservations.
 * LateWrites is copied from the message controller when the group is created,
 * and says whether such late messages can still arrive after release. Line
 * groups have no message controller and keep it at Arrive, which they never use.
 */
struct __InterruptGroup {
    struct __InterruptGroup*      Next;
    uuid_t                        Handle;
    uuid_t                        Owner;
    uuid_t                        ControllerID;
    DeviceInterruptLine_t         FixedLine;
    struct __InterruptBusLease    Bus;
    InterruptSourceKind_t         Kind;
    uint32_t                      Count;
    int                           KernelHandlers;
    int                           Updating;
    int                           Unbinding;
    int                           EverEnabled;
    InterruptMessageLateWrites_t  LateWrites;
    _Atomic(int)                  Enabled;
    struct __InterruptGroupVector Vectors[];
};

static Spinlock_t               g_groupLock = OS_SPINLOCK_INIT;
static struct __InterruptGroup* g_groups;
static uint32_t                 g_groupGeneration;

static struct __InterruptGroup*
__FindGroup(
    _In_ uuid_t handle)
{
    struct __InterruptGroup* group = g_groups;
    while (group != NULL && group->Handle != handle) {
        group = group->Next;
    }
    return group;
}

// Mark the group busy before dropping the registry lock. This keeps release
// from freeing it while an operation maps resources or waits for handlers.
static oserr_t
__BeginGroup(
    _In_  uuid_t                   handle,
    _Out_ struct __InterruptGroup** groupOut)
{
    struct __InterruptGroup* group;
    
    if (InterruptGetActiveStatus()) {
        return OS_EINVALPARAMS;
    }
    
    SpinlockAcquireIrq(&g_groupLock);
    group = __FindGroup(handle);
    if (group == NULL) {
        SpinlockReleaseIrq(&g_groupLock);
        return OS_ENOENT;
    }
    
    if (group->Updating) {
        SpinlockReleaseIrq(&g_groupLock);
        return OS_EBUSY;
    }
    
    // Set Updating before releasing the lock. Other threads must wait until
    // this operation finishes before they can change or free the group.
    group->Updating = 1;
    SpinlockReleaseIrq(&g_groupLock);
    
    *groupOut = group;
    return OS_EOK;
}

static void
__EndGroup(
    _In_ struct __InterruptGroup* group)
{
    SpinlockAcquireIrq(&g_groupLock);
    group->Updating = 0;
    SpinlockReleaseIrq(&g_groupLock);
}

static oserr_t
__ValidateGroupRequest(
    _In_ const InterruptGroupRequest_t* request,
    _In_ int                           kernelHandlers)
{
    if (InterruptGetActiveStatus()) {
        return OS_EINVALPARAMS;
    }

    if (kernelHandlers != 0 && kernelHandlers != 1) {
        return OS_EINVALPARAMS;
    }
    
    if (request->Minimum == 0 ||
        request->Minimum > request->Optimal ||
        request->Minimum > INTERRUPT_GROUP_LIMIT) {
        return OS_EINVALPARAMS;
    }
    
    if (request->Kind < InterruptSourceLine || request->Kind > InterruptSourceMessage) {
        WARNING("InterruptGroupCreate: invalid resource kind %u", request->Kind);
        return OS_EINVALPARAMS;
    }
    
    // A hardware line requires exactly one vector. Only message interrupts
    // can request a range of vector counts.
    if (request->Kind != InterruptSourceMessage &&
        (request->Minimum != 1 || request->Optimal != 1)) {
        return OS_EINVALPARAMS;
    }
    
    if (request->Kind == InterruptSourceMessage &&
        (request->Line.Line || request->Line.Pin || request->Line.AcpiConform)) {
        return OS_EINVALPARAMS;
    }
    
    if (request->Kind == InterruptSourceLine && request->ControllerID != UUID_INVALID) {
        return OS_EINVALPARAMS;
    }

    if ((request->Flags & ~INTERRUPT_EXCLUSIVE) != 0) {
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

// This is safe only before handlers or hardware have been attached.
static void
__DiscardReservedGroup(
    _In_ struct __InterruptGroup* group)
{
    uint32_t i;
    for (i = 0; i < group->Count; i++) {
        InterruptRelease(group->Vectors[i].Id, 0);
    }
    kfree(group);
}

oserr_t
InterruptGroupCheckOwner(
    _In_ uuid_t handle)
{
    struct __InterruptGroup* group;
    oserr_t                  status;

    SpinlockAcquireIrq(&g_groupLock);
    group = __FindGroup(handle);
    if (group == NULL) {
        status = OS_ENOENT;
    } else if (group->KernelHandlers || group->Owner != InterruptCurrentOwner()) {
        status = OS_EPERMISSIONS;
    } else {
        status = OS_EOK;
    }
    SpinlockReleaseIrq(&g_groupLock);
    return status;
}

static oserr_t
__ReserveGroup(
    _In_  const InterruptGroupRequest_t* request,
    _In_  int                            kernelHandlers,
    _Out_ struct __InterruptGroup**      groupOut)
{
    struct __InterruptGroup*       group;
    uint32_t                       capacity;
    uint32_t                       available;
    uint32_t                       ordinal;
    InterruptDescriptor_t          descriptor;
    struct __InterruptGroupVector* vector;
    SystemInterrupt_t*             entry;
    SystemInterruptController_t*   controller;
    InterruptMessageLateWrites_t   lateWrites = InterruptMessageLateWritesArrive;
    unsigned int                   flags = kernelHandlers ? INTERRUPT_KERNEL : 0;
    oserr_t                        status = OS_EBUSY;
    
    // Use the resource kind selected by the caller. If the message controller
    // has no vectors left, fail the request instead of allocating a legacy line.
    capacity = request->Optimal;
    if (capacity > INTERRUPT_GROUP_LIMIT) {
        capacity = INTERRUPT_GROUP_LIMIT;
    }

    if (request->Kind == InterruptSourceMessage) {
        // Read the controller's LateWrites value before any vector is reserved.
        // It decides whether a released vector keeps its table slot (see
        // __ShouldKeepGroupVector). Controllers live until shutdown, so the
        // value cannot change while the group exists.
        status = InterruptMessageControllerLookup(request->ControllerID, kernelHandlers, &controller);
        if (status != OS_EOK) {
            TRACE("__ReserveGroup: no message controller %u for kernel handlers %d: %u",
                  request->ControllerID, kernelHandlers, status);
            return status;
        }
        lateWrites = InterruptMessageControllerLateWrites(controller);

        status = InterruptGetMessageCapacity(request->ControllerID, kernelHandlers, &available);
        if (status != OS_EOK) {
            return status;
        }
        if (available == 0) {
            return OS_ENOTSUPPORTED;
        }

        // Limit the count to the available vectors, but require the requested minimum.
        if (capacity > available) {
            capacity = available;
        }
        
        if (capacity < request->Minimum) {
            return OS_EBUSY;
        }
        
        flags |= INTERRUPT_MSI | INTERRUPT_EXCLUSIVE;
    } else {
        if (request->Line.Line < 0) {
            return OS_ENOENT;
        }

        if (request->Kind == InterruptSourceFixedLine) {
            if (!(request->Line.AcpiConform & INTERRUPT_ACPICONFORM_FIXED)) {
                return OS_EINVALPARAMS;
            }

            status = InterruptLineSourceValidate(request->ControllerID, request->Line.Line);
            if (status != OS_EOK) {
                return status;
            }
        }

        flags |= request->Flags;
    }

    group = kmalloc(sizeof(struct __InterruptGroup) + (capacity * sizeof(struct __InterruptGroupVector)));
    if (group == NULL) {
        return OS_EOOM;
    }
    memset(group, 0, sizeof(struct __InterruptGroup) + (capacity * sizeof(struct __InterruptGroupVector)));
    
    // Handlers can run after the caller binds them and enables the group.
    atomic_init(&group->Enabled, 0);
    group->Owner = InterruptCurrentOwner();
    group->KernelHandlers = kernelHandlers;
    group->Kind = request->Kind;
    group->ControllerID = request->ControllerID;
    group->FixedLine = request->Line;
    group->LateWrites = lateWrites;

    // A candidate can be taken after enumeration. If it is busy, try the next one.
    for (ordinal = 0; group->Count < capacity; ordinal++) {
        descriptor = (InterruptDescriptor_t) {0};
        vector = &group->Vectors[group->Count];
        
        if (request->Kind != InterruptSourceMessage) {
            descriptor.Line = request->Line.Line;
            descriptor.Pin = request->Line.Pin;
            descriptor.AcpiConform = request->Line.AcpiConform;
            status = InterruptReserve(&descriptor, flags, &vector->Id);
        } else {
            if (ordinal >= available) {
                break;
            }
            
            status = InterruptReserveMessage(
                request->ControllerID,
                ordinal,
                flags,
                &vector->Id,
                &vector->Message
            );
        }

        // Another group may reserve this vector first. If it is busy, try the
        // next message vector.
        if (status == OS_EBUSY && request->Kind == InterruptSourceMessage) {
            continue;
        }
        if (status != OS_EOK) {
            goto fail;
        }
        
        entry = InterruptGet(vector->Id);
        entry->GroupEnabled = &group->Enabled;
        InterruptPut(entry);
        
        // Cleanup uses Count, so update it only after a reservation succeeds.
        group->Count++;
    }
    if (group->Count < request->Minimum) {
        status = OS_EBUSY;
        goto fail;
    }

    *groupOut = group;
    return OS_EOK;

fail:
    // Nothing is bound or enabled yet. InterruptRelease waits for active dispatch
    // readers before the group memory is freed.
    __DiscardReservedGroup(group);
    return status;
}

oserr_t
InterruptGroupCreate(
    _In_  const InterruptGroupRequest_t* request,
    _In_  int                            kernelHandlers,
    _Out_ InterruptGroupResult_t*        result)
{
    struct __InterruptGroup* group = NULL;
    oserr_t                  status = OS_ENOTSUPPORTED;
    
    if (request == NULL || result == NULL) {
        return OS_EINVALPARAMS;
    }

    status = __ValidateGroupRequest(request, kernelHandlers);
    if (status != OS_EOK) {
        return status;
    }

    TRACE("InterruptGroupCreate(kind=%u, controller=%u, count=%u/%u)",
          request->Kind, request->ControllerID, request->Minimum, request->Optimal);
    status = __ReserveGroup(request, kernelHandlers, &group);
    if (status != OS_EOK) {
        TRACE("InterruptGroupCreate: reservation failed: %u", status);
        return status;
    }

    SpinlockAcquireIrq(&g_groupLock);
    // The generation is the upper 16 bits of the handle. Keep every group
    // generation unique, even if returning the handle to the caller later
    // fails, so a released handle never names a newer group. After 65535
    // groups, no more groups can be created until reboot.
    if (g_groupGeneration == (UINT32_MAX >> 16U)) {
        SpinlockReleaseIrq(&g_groupLock);
        __DiscardReservedGroup(group);
        return OS_EOOM;
    }
    
    // Mark this as a group handle so it cannot be mistaken for a descriptor ID.
    group->Handle = (++g_groupGeneration << 16U) | INTERRUPT_GROUP_TAG;
    
    group->Next = g_groups;
    g_groups = group;
    SpinlockReleaseIrq(&g_groupLock);
    
    result->Handle = group->Handle;
    result->Count = group->Count;
    result->Kind = group->Kind;
    return OS_EOK;
}

oserr_t
InterruptGroupBind(
    _In_ uuid_t                    handle,
    _In_ uint32_t                  index,
    _In_ InterruptResourceTable_t* resources)
{
    SystemInterrupt_t*       entry;
    struct __InterruptGroup* group;
    oserr_t                  status;

    status = __BeginGroup(handle, &group);
    if (status != OS_EOK) {
        return status;
    }

    if (index >= group->Count) {
        status = OS_EINVALPARAMS;
    } else if (atomic_load(&group->Enabled)) {
        status = OS_EBUSY;
    } else if (group->Unbinding) {
        status = OS_EBUSY;
    } else if (group->Bus.Closed) {
        status = OS_EPERMISSIONS;
    } else {
        status = InterruptBind(group->Vectors[index].Id, resources);
        if (status == OS_EOK) {
            entry = InterruptGet(group->Vectors[index].Id);

            // Add the bus callback while the driver handler is still disabled.
            // The group holds the reference, so this entry only needs the pointer.
            entry->BusHandler = group->Vectors[index].BusHandler;
            InterruptPut(entry);
        }
    }
    
    __EndGroup(group);
    return status;
}

oserr_t
InterruptGroupGetMessage(
    _In_  uuid_t              handle,
    _In_  uint32_t            index,
    _Out_ InterruptMessage_t* message)
{
    struct __InterruptGroup* group;
    oserr_t                  status;
    
    if (message == NULL) {
        return OS_EINVALPARAMS;
    }
    
    status = __BeginGroup(handle, &group);
    if (status != OS_EOK) {
        return status;
    }
    
    if (index >= group->Count) {
        status = OS_EINVALPARAMS;
    } else if (group->Kind != InterruptSourceMessage) {
        status = OS_ENOTSUPPORTED;
    } else {
        if (group->Unbinding) {
            status = OS_EBUSY;
        } else if (group->Vectors[index].Id == UUID_INVALID) {
            status = OS_ENOENT;
        } else {
            *message = group->Vectors[index].Message;
        }
    }
    
    __EndGroup(group);
    return status;
}

static oserr_t
__DisableGroup(
    _In_ struct __InterruptGroup* group)
{
    oserr_t current;
    oserr_t status = OS_EOK;

    // Stop new handler calls for the whole group before disabling individual
    // vectors. Otherwise a later vector could still run during partial shutdown.
    atomic_store(&group->Enabled, 0);
    for (uint32_t i = 0; i < group->Count; i++) {
        if (group->Vectors[i].Id == UUID_INVALID) {
            continue;
        }
        
        current = InterruptSetEnabled(group->Vectors[i].Id, 0);
        if (current != OS_EOK) {
            // Try the remaining vectors too, then return the last error.
            status = current;
        }
    }

    if (status != OS_EOK) {
        // If stopping the controller fails, a descriptor may still have Enabled
        // set. Block binding and enabling until cleanup finishes, including
        // calls through InterruptGroupSetEnabled.
        group->Unbinding = 1;
    }

    return status;
}

static oserr_t
__ValidateGroupBindings(
    _In_ struct __InterruptGroup* group)
{
    SystemInterrupt_t* entry;

    // Check every handler first. A missing binding must not leave a partly
    // enabled group.
    for (uint32_t i = 0; i < group->Count; i++) {
        entry = InterruptGet(group->Vectors[i].Id);
        if (entry == NULL) {
            return OS_EINVALPARAMS;
        }
        
        if (!entry->Bound || entry->Unbinding) {
            InterruptPut(entry);
            return OS_EINVALPARAMS;
        }
        
        InterruptPut(entry);
    }
    return OS_EOK;
}

static oserr_t
__EnableGroup(
    _In_ struct __InterruptGroup* group)
{
    oserr_t status;

    if (atomic_load(&group->Enabled)) {
        return OS_EOK;
    }
    
    if (group->Unbinding) {
        return OS_EBUSY;
    }

    // All handlers must be ready before enabling the first vector.
    status = __ValidateGroupBindings(group);
    for (uint32_t i = 0; status == OS_EOK && i < group->Count; i++) {
        status = InterruptSetEnabled(group->Vectors[i].Id, 1);
    }

    if (status != OS_EOK) {
        // Some controller entries may already be enabled. The shared Enabled
        // flag is still clear, so no handler runs while we disable them again.
        (void)__DisableGroup(group);
        return status;
    }

    // All vectors are enabled. Record that device messages may now arrive,
    // including after the group is disabled.
    group->EverEnabled = 1;
    atomic_store(&group->Enabled, 1);
    return OS_EOK;
}

oserr_t
InterruptGroupSetEnabled(
    _In_ uuid_t handle,
    _In_ int    enable)
{
    struct __InterruptGroup* group;
    oserr_t                  status;

    if (enable != 0 && enable != 1) {
        return OS_EINVALPARAMS;
    }
    
    status = __BeginGroup(handle, &group);
    if (status != OS_EOK) {
        return status;
    }
    
    if (!enable) {
        status = __DisableGroup(group);
    } else {
        status = __EnableGroup(group);
    }
    
    __EndGroup(group);
    return status;
}

static int
__ShouldKeepGroupVector(
    _In_ const struct __InterruptGroup* group)
{
    // Decides whether the release of a vector keeps its table slot until reboot
    // (retire) or frees it for the next reservation (a plain release). PCI
    // message interrupts are memory writes, and a write may still be on its way
    // after a user driver stops its device. Kernel handlers, line groups and
    // groups that were never enabled have no such write, and always get a
    // plain release. For the others the controller decides:
    // - InterruptMessageLateWritesArrive (x86, the Pi 4 and Pi 5 MSI blocks):
    //   any device can write any message number, so a late write could reach
    //   the next driver that gets the same slot. Keep the slot instead.
    // - InterruptMessageLateWritesDropped (the GICv3 ITS): the backend's
    //   Release makes the hardware drop every later write, so the slot can be
    //   given out again.
    return !group->KernelHandlers &&
        group->EverEnabled &&
        group->Kind == InterruptSourceMessage &&
        group->LateWrites == InterruptMessageLateWritesArrive;
}

static oserr_t
__UnbindGroup(
    _In_ struct __InterruptGroup* group)
{
    oserr_t current;
    oserr_t status = OS_EOK;

    group->Unbinding = 1;
    
    // Try every vector even if an earlier one fails. Unbinding blocks binding
    // and enabling until all mappings have been removed.
    for (uint32_t i = 0; i < group->Count; i++) {
        if (group->Vectors[i].Id == UUID_INVALID) {
            continue;
        }
        current = InterruptUnbind(group->Vectors[i].Id);
        if (current != OS_EOK) {
            // Keep going so we still try to remove the other mappings.
            status = current;
        }
    }
    
    // On failure, keep the group blocked from binding or enabling. The caller
    // can retry unbind or release to finish cleanup.
    if (status == OS_EOK) {
        group->Unbinding = 0;
    }
    return status;
}

oserr_t
InterruptGroupDisable(
    _In_ uuid_t handle)
{
    struct __InterruptGroup* group;
    oserr_t                  status;

    status = __BeginGroup(handle, &group);
    if (status != OS_EOK) {
        return status;
    }

    // Disable must wait for handlers and remove their mappings. Keep the group
    // busy across both steps so another thread cannot bind or enable it between
    // them. If stopping the controller fails, cleanup must finish before reuse.
    group->Unbinding = 1;

    status = __DisableGroup(group);
    if (status == OS_EOK) {
        status = __UnbindGroup(group);
    }
    if (status != OS_EOK) {
        ERROR("InterruptGroupDisable: group %u cleanup failed: %u; retry required", handle, status);
    }

    __EndGroup(group);
    return status;
}

oserr_t
InterruptGroupUnbind(
    _In_ uuid_t handle)
{
    struct __InterruptGroup* group;
    oserr_t                  status;

    status = __BeginGroup(handle, &group);
    if (status != OS_EOK) {
        return status;
    }

    if (atomic_load(&group->Enabled)) {
        status = OS_EBUSY;
    } else {
        status = __UnbindGroup(group);
    }
    
    __EndGroup(group);
    return status;
}

static oserr_t
__ReleaseGroup(
    _In_ struct __InterruptGroup* group,
    _In_ int                      reap)
{
    struct __InterruptGroup** link;
    oserr_t                   status;
    uint32_t                  i;
    
    // Stop new handler calls before touching any vector. Ordinary release expects
    // the caller to have stopped device writes. After driver death the device
    // may still send interrupts, so message slots are kept unless the
    // controller drops late writes (__ShouldKeepGroupVector).
    atomic_store(&group->Enabled, 0);
    if (!reap) {
        status = __DisableGroup(group);
        if (status == OS_EOK) {
            status = __UnbindGroup(group);
        }
        if (status != OS_EOK) {
            __EndGroup(group);
            return status;
        }
    }

    // Reaping also disables and unmaps each vector here. Keep the group and
    // its bus handler references if any step fails, so another worker can retry.
    group->Unbinding = 1;
    for (i = 0; i < group->Count; i++) {
        if (group->Vectors[i].Id == UUID_INVALID) {
            continue;
        }
        
        if (reap) {
            status = InterruptReap(group->Vectors[i].Id, __ShouldKeepGroupVector(group));
        } else {
            status = InterruptRelease(group->Vectors[i].Id, __ShouldKeepGroupVector(group));
        }
        
        if (status != OS_EOK) {
            __EndGroup(group);
            return status;
        }
        group->Vectors[i].Id = UUID_INVALID;
    }

    SpinlockAcquireIrq(&g_groupLock);
    link = &g_groups;
    // Every vector has been released or left disabled until reboot.
    while (*link != group) {
        link = &(*link)->Next;
    }
    *link = group->Next;
    SpinlockReleaseIrq(&g_groupLock);
    
    // All running handlers have finished, including those from an earlier
    // cleanup attempt. Drop the bus handler references so the bus can release
    // their mappings.
    for (i = 0; i < group->Count; i++) {
        InterruptBusHandlerPut(group->Vectors[i].BusHandler);
    }

    kfree(group);
    return OS_EOK;
}

oserr_t
InterruptGroupRelease(
    _In_ uuid_t handle)
{
    struct __InterruptGroup* group;
    oserr_t                  status;

    status = __BeginGroup(handle, &group);
    if (status != OS_EOK) {
        return status;
    }

    if (group->Bus.BusID != UUID_INVALID && !group->Bus.Closed) {
        // The bus must stop hardware writes and close its attachment before
        // the driver can release the group.
        __EndGroup(group);
        return OS_EBUSY;
    }
    return __ReleaseGroup(group, 0);
}

oserr_t
InterruptGroupReap(
    _In_ uuid_t handle)
{
    struct __InterruptGroup* group;
    oserr_t                  status;

    status = __BeginGroup(handle, &group);
    if (status != OS_EOK) {
        return status;
    }

    // All native threads share the process identity. The driver process must
    // have exited before we clean up its group, even if one worker has exited.
    if (group->KernelHandlers || LookupGlobalHandle(group->Owner, HandleTypeMSContext) != NULL) {
        __EndGroup(group);
        return OS_EBUSY;
    }
    
    // The driver is gone and cannot confirm what its hardware may still send.
    // Treat its message slots as previously used, even if enable was not recorded.
    group->EverEnabled = 1;
    status = __ReleaseGroup(group, 1);
    
    // Reserve OS_ENOENT for a missing group. Vector cleanup may need a retry.
    return status == OS_ENOENT ? OS_EUNKNOWN : status;
}

static oserr_t
__ProviderGroupIdle(
    _In_ struct __InterruptGroup* group)
{
    SystemInterrupt_t* entry;
    uint32_t          i;
    int               bound;

    if (atomic_load(&group->Enabled) || group->Unbinding) {
        return OS_EBUSY;
    }

    // Each handler must be unbound before detaching the bus. InterruptUnbind
    // waits for running handlers and clears the bus callback pointer before
    // clearing Bound. If cleanup fails, Bound stays set and we return busy.
    for (i = 0; i < group->Count; i++) {
        entry = InterruptGet(group->Vectors[i].Id);
        if (entry == NULL) {
            return OS_EBUSY;
        }
        bound = entry->Bound;

        InterruptPut(entry);
        if (bound) {
            return OS_EBUSY;
        }
    }
    return OS_EOK;
}

static oserr_t
__BusAttachGroup(
    _InOut_ struct __InterruptGroup*           group,
    _In_    const InterruptBusAttachRequest_t* request)
{
    struct __InterruptGroupVector* vector;
    oserr_t                        status;
    uint32_t                       i;

    if (group->Bus.Closed) {
        return OS_ENOENT;
    }
    
    if (group->Count != request->Count) {
        return OS_EINVALPARAMS;
    }
    if (group->Kind == InterruptSourceFixedLine) {
        if (group->ControllerID != request->ControllerID ||
            group->FixedLine.Line != (int)request->Line || request->Vectors[0].Completion != UUID_INVALID) {
            return OS_EINVALPARAMS;
        }
        
        if (group->FixedLine.AcpiConform != request->LineFlags) {
            return OS_EINVALPARAMS;
        }
    } else if (group->ControllerID != request->ControllerID || request->Line != 0 || request->LineFlags != 0) {
        return OS_EINVALPARAMS;
    }

    if (group->Bus.BusID != UUID_INVALID) {
        // Returning messages to the bus may have failed after attachment
        // succeeded. Accept the same request even if the driver has since bound
        // or enabled its handlers. Compare input handles only. Message is output.
        // Do not add references again or change callbacks that could be running.
        for (i = 0; i < group->Count; i++) {
            if (group->Vectors[i].BusHandlerHandle != request->Vectors[i].Completion) {
                return OS_EBUSY;
            }
        }
        goto messages;
    }
    
    status = __ProviderGroupIdle(group);
    if (status != OS_EOK) {
        return status;
    }
    
    // No handlers are bound and Updating excludes other group operations. Take
    // one reference per callback before recording the bus's attachment.
    // If any callback is unavailable, undo all earlier references below.
    for (i = 0; i < group->Count; i++) {
        vector = &group->Vectors[i];
        if (request->Vectors[i].Completion != UUID_INVALID) {
            status = InterruptBusHandlerAcquire(
                request->Vectors[i].Completion,
                &vector->BusHandler
            );
            if (status != OS_EOK) {
                goto rollback;
            }
        }
    }

    // Record the attachment before returning messages for the bus to program.
    // InterruptGroupBind takes its bus callback from this group each time,
    // including when the driver binds again after an unbind.
    for (i = 0; i < group->Count; i++) {
        group->Vectors[i].BusHandlerHandle = request->Vectors[i].Completion;
    }

    group->Bus.BusID = InterruptCurrentOwner();
    group->Bus.DeviceID = request->Device;

messages:
    // Return the kernel's reserved message for each vector. Never accept an
    // address or data value from the bus as the identity of a reservation.
    for (i = 0; i < group->Count; i++) {
        vector = &group->Vectors[i];
        request->Vectors[i].Message.AddressLow = (uint32_t)vector->Message.Address;
        request->Vectors[i].Message.AddressHigh = (uint32_t)(vector->Message.Address >> 32U);
        request->Vectors[i].Message.Data = vector->Message.Data;
    }
    return OS_EOK;

rollback:
    // The failed call added no reference. Release the references from earlier
    // vectors. No bus has been recorded yet, so attachment can be retried.
    while (i != 0) {
        i--;
        InterruptBusHandlerPut(group->Vectors[i].BusHandler);
        group->Vectors[i].BusHandler = NULL;
    }
    return status;
}

static oserr_t
__BusCloseGroup(
    _InOut_ struct __InterruptGroup* group,
    _In_    uuid_t                   device)
{
    uint32_t i;
    oserr_t  status;

    if (group->Bus.Closed) {
        return OS_EOK;
    }

    status = __ProviderGroupIdle(group);
    if (status != OS_EOK) {
        return status;
    }
    
    // Close can arrive before an earlier attachment request has been processed.
    // Remember closure in the group even if nothing was attached, so that delayed
    // request cannot restart a device whose shutdown has already been requested.
    group->Bus.BusID = InterruptCurrentOwner();
    group->Bus.DeviceID = device;
    group->Bus.Closed = 1;
    
    for (i = 0; i < group->Count; i++) {
        InterruptBusHandlerPut(group->Vectors[i].BusHandler);
        group->Vectors[i].BusHandler = NULL;
    }
    return OS_EOK;
}

static oserr_t
__BeginBusGroup(
    _In_  uuid_t                    handle,
    _In_  uuid_t                    principal,
    _In_  uuid_t                    device,
    _Out_ struct __InterruptGroup** groupOut)
{
    struct __InterruptGroup* group;
    oserr_t                  status;

    if (principal == UUID_INVALID || device == UUID_INVALID) {
        return OS_EPERMISSIONS;
    }

    if (handle == UUID_INVALID) {
        return OS_EINVALPARAMS;
    }
    
    status = __BeginGroup(handle, &group);
    if (status != OS_EOK) {
        return status;
    }
    
    // The bus must get Principal from the message transport's verified sender.
    // It must match the process that created the group. Attachment supports
    // message interrupts and validated native fixed lines. After attachment,
    // the calling bus and device must also match the recorded IDs.
    if (group->KernelHandlers || group->Owner != principal) {
        status = OS_EPERMISSIONS;
    } else if (group->Kind == InterruptSourceLine) {
        status = OS_ENOTSUPPORTED;
    } else if (group->Bus.BusID != UUID_INVALID &&
               (group->Bus.BusID != InterruptCurrentOwner() ||
                group->Bus.DeviceID != device)) {
        status = OS_EPERMISSIONS;
    } else {
        *groupOut = group;
        return OS_EOK;
    }
    __EndGroup(group);
    return status;
}

oserr_t
InterruptGroupBusAttach(
    _In_ const InterruptBusAttachRequest_t* request)
{
    struct __InterruptGroup* group;
    oserr_t                  status;

    if (request->Count == 0 || request->Count > INTERRUPT_BUS_MAX_VECTORS) {
        return OS_EINVALPARAMS;
    }

    if (request->Vectors == NULL) {
        return OS_EINVALPARAMS;
    }
    
    status = __BeginBusGroup(
        request->Allocation,
        request->Principal,
        request->Device,
        &group
    );
    if (status != OS_EOK) {
        return status;
    }
    
    status = __BusAttachGroup(group, request);
    __EndGroup(group);
    return status;
}

oserr_t
InterruptGroupBusStatus(
    _In_ uuid_t handle,
    _In_ uuid_t principal,
    _In_ uuid_t device)
{
    struct __InterruptGroup* group;
    oserr_t                  status;

    status = __BeginBusGroup(handle, principal, device, &group);
    if (status != OS_EOK) {
        return status;
    }

    // This checks the current state. The driver can disable the group again
    // after __EndGroup allows other operations to proceed.
    status = !group->Bus.Closed && group->Bus.BusID != UUID_INVALID &&
        atomic_load(&group->Enabled) ? OS_EOK : OS_EBUSY;
    __EndGroup(group);
    return status;
}

oserr_t
InterruptGroupBusClose(
    _In_ uuid_t handle,
    _In_ uuid_t principal,
    _In_ uuid_t device)
{
    struct __InterruptGroup* group;
    oserr_t                  status;

    status = __BeginBusGroup(handle, principal, device, &group);
    if (status != OS_EOK) {
        return status;
    }
    
    status = __BusCloseGroup(group, device);
    __EndGroup(group);
    return status;
}
