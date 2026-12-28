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
 * Reserve, bind, enable, disable, unbind, and release interrupt groups.
 */

#include <heap.h>
#include <string.h>

#include "internal.h"

Spinlock_t               g_groupLock = OS_SPINLOCK_INIT;
struct __InterruptGroup* g_groups;
static uint32_t          g_groupGeneration;

struct __InterruptGroup*
__FindGroup(
    _In_ uuid_t handle)
{
    struct __InterruptGroup* group = g_groups;

    while (group != NULL && group->Handle != handle) {
        group = group->Next;
    }
    return group;
}

// Checks that the caller may use the group. A process may use only the groups it
// created, and never a group with kernel handlers. The caller holds g_groupLock.
static oserr_t
__CheckGroupCaller(
    _In_ const struct __InterruptGroup* group,
    _In_ InterruptGroupCaller_t         caller)
{
    if (caller == InterruptGroupCallerKernel) {
        return OS_EOK;
    }
    if (group->KernelHandlers || group->Owner != InterruptCurrentOwner()) {
        return OS_EPERMISSIONS;
    }
    return OS_EOK;
}

static void
__FreeGroup(
    _In_ struct __InterruptGroup* group)
{
    MutexDestruct(&group->Lock);
    kfree(group);
}

oserr_t
__WaitForGroup(
    _In_ struct __InterruptGroup* group)
{
    enum __InterruptGroupListing listing;

    MutexLock(&group->Lock);

    // The thread that held the group before us may have released it.
    SpinlockAcquireIrq(&g_groupLock);
    listing = group->Listing;
    SpinlockReleaseIrq(&g_groupLock);
    if (listing == __InterruptGroupReleased) {
        __EndGroup(group);
        return OS_ENOENT;
    }
    return OS_EOK;
}

// The caller is checked before the wait, so a process that may not use the group
// always gets OS_EPERMISSIONS at once, also while another thread works on it.
oserr_t
__BeginGroup(
    _In_  InterruptGroupCaller_t    caller,
    _In_  uuid_t                    handle,
    _Out_ struct __InterruptGroup** groupOut)
{
    struct __InterruptGroup* group;
    oserr_t                  status;

    // An interrupt handler can't wait, so refuse it before anything else.
    if (InterruptGetActiveStatus()) {
        return OS_EINVALPARAMS;
    }

    SpinlockAcquireIrq(&g_groupLock);
    group = __FindGroup(handle);
    if (group == NULL) {
        SpinlockReleaseIrq(&g_groupLock);
        return OS_ENOENT;
    }

    status = __CheckGroupCaller(group, caller);
    if (status != OS_EOK) {
        SpinlockReleaseIrq(&g_groupLock);
        return status;
    }
    
    // Count this thread before dropping the spinlock. The group then stays
    // allocated while we wait, even if another thread releases it.
    group->Users++;
    SpinlockReleaseIrq(&g_groupLock);

    status = __WaitForGroup(group);
    if (status != OS_EOK) {
        return status;
    }

    *groupOut = group;
    return OS_EOK;
}

void
__EndGroup(
    _In_ struct __InterruptGroup* group)
{
    int isLast;

    // Unlock before letting go. MutexUnlock still reads the mutex after the next
    // thread can take it, so this thread must be counted until it returns.
    MutexUnlock(&group->Lock);

    SpinlockAcquireIrq(&g_groupLock);
    group->Users--;
    isLast = group->Users == 0 && group->Listing == __InterruptGroupReleased;
    SpinlockReleaseIrq(&g_groupLock);

    // Nobody can find a released group any more, so without users nothing can
    // reach it.
    if (isLast) {
        __FreeGroup(group);
    }
}

static oserr_t
__ValidateGroupRequest(
    _In_ const InterruptGroupRequest_t* request,
    _In_ int                            kernelHandlers)
{
    if (InterruptGetActiveStatus()) {
        WARNING("InterruptGroupCreate: a group can't be created in interrupt context");
        return OS_EINVALPARAMS;
    }

    if (kernelHandlers != 0 && kernelHandlers != 1) {
        WARNING("InterruptGroupCreate: invalid kernel handlers value %d", kernelHandlers);
        return OS_EINVALPARAMS;
    }

    if (request->Minimum == 0 ||
        request->Minimum > request->Optimal ||
        request->Minimum > INTERRUPT_GROUP_LIMIT) {
        WARNING("InterruptGroupCreate: invalid minimum %u with optimal %u, a group has 1 to %u vectors",
                request->Minimum, request->Optimal, INTERRUPT_GROUP_LIMIT);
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
        WARNING("InterruptGroupCreate: a line has one vector, not minimum %u and optimal %u",
                request->Minimum, request->Optimal);
        return OS_EINVALPARAMS;
    }

    if (request->Kind == InterruptSourceMessage &&
        (request->Line.Line || request->Line.Pin || request->Line.AcpiConform)) {
        WARNING("InterruptGroupCreate: a message group names line %d, pin %d, conform 0x%x",
                request->Line.Line, request->Line.Pin, request->Line.AcpiConform);
        return OS_EINVALPARAMS;
    }

    if (request->Kind == InterruptSourceLine && request->ControllerID != UUID_INVALID) {
        WARNING("InterruptGroupCreate: line %d names controller %u, which only a fixed line may do",
                request->Line.Line, request->ControllerID);
        return OS_EINVALPARAMS;
    }

    if ((request->Flags & ~(INTERRUPT_EXCLUSIVE | INTERRUPT_ONESHOT)) != 0) {
        WARNING("InterruptGroupCreate: unknown flags 0x%x", request->Flags);
        return OS_EINVALPARAMS;
    }

    // A message is an edge that never fires again on its own, so it needs no
    // hold (O7). Refusing it keeps a driver from believing it has one.
    if (request->Kind == InterruptSourceMessage && (request->Flags & INTERRUPT_ONESHOT)) {
        WARNING("InterruptGroupCreate: a message group can't be one-shot");
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

// This is safe only before handlers or hardware have been attached.
// A vector whose release fails stays reserved until reboot. The caller never got
// the group, so nothing else knows the ID or can release it later. It is disabled
// and has no handler, so dispatch skips it, but its table slot and what its
// controller holds for it are lost. The other vectors are still released.
// The group is freed here, so a vector that stays must not point at its enable
// flag any more.
static void
__DiscardReservedGroup(
    _In_ struct __InterruptGroup* group)
{
    uint32_t i;
    oserr_t  status;

    for (i = 0; i < group->Count; i++) {
        status = InterruptRelease(group->Vectors[i].Id, 0);
        if (status != OS_EOK) {
            ERROR("__DiscardReservedGroup: InterruptRelease id %u failed, it stays reserved: %u",
                  group->Vectors[i].Id, status);

            status = InterruptAttachGroupFlag(group->Vectors[i].Id, NULL);
            if (status != OS_EOK) {
                ERROR("__DiscardReservedGroup: removing the group flag of id %u failed: %u",
                      group->Vectors[i].Id, status);
            }
        }
    }
    __FreeGroup(group);
}

static oserr_t
__ReserveGroup(
    _In_  const InterruptGroupRequest_t* request,
    _In_  int                            kernelHandlers,
    _Out_ struct __InterruptGroup**      groupOut)
{
    struct __InterruptGroup*       group;
    uint32_t                       capacity;
    uint32_t                       available = 0;
    uint32_t                       ordinal;
    InterruptDescriptor_t          descriptor;
    struct __InterruptGroupVector* vector;
    SystemInterruptController_t*   controller = NULL;
    InterruptMessageLateWrites_t   lateWrites = InterruptMessageLateWritesArrive;
    int                            systemLine = INTERRUPT_NONE;
    unsigned int                   flags = kernelHandlers ? INTERRUPT_KERNEL : 0;
    oserr_t                        status = OS_EBUSY;
    
    // Use the resource kind selected by the caller. If the message controller
    // has no vectors left, fail the request instead of allocating a legacy line.
    capacity = request->Optimal;
    if (capacity > INTERRUPT_GROUP_LIMIT) {
        capacity = INTERRUPT_GROUP_LIMIT;
    }

    if (request->Kind == InterruptSourceMessage) {
        // Resolve the message controller once and read its LateWrites value
        // and capacity before any vector is reserved. LateWrites decides
        // whether a released vector keeps its table slot (see
        // __ShouldKeepGroupVector). Controllers live until shutdown, so the
        // pointer and LateWrites value remain valid for the life of the group.
        status = InterruptMessageControllerLookup(request->ControllerID, kernelHandlers, &controller);
        if (status != OS_EOK) {
            WARNING("__ReserveGroup: no message controller %u for kernel handlers %d: %u",
                    request->ControllerID, kernelHandlers, status);
            return status;
        }
        lateWrites = InterruptMessageControllerLateWrites(controller);
        available = InterruptMessageControllerCapacity(controller);
        if (available == 0) {
            WARNING("__ReserveGroup: message controller %u has no messages", request->ControllerID);
            return OS_ENOTSUPPORTED;
        }

        // Limit the count to the available vectors, but require the requested minimum.
        if (capacity > available) {
            capacity = available;
        }
        
        if (capacity < request->Minimum) {
            WARNING("__ReserveGroup: message controller %u has %u messages, but the minimum is %u",
                    request->ControllerID, capacity, request->Minimum);
            return OS_EBUSY;
        }
        
        flags |= INTERRUPT_MSI | INTERRUPT_EXCLUSIVE;
    } else {
        if (request->Line.Line < 0) {
            WARNING("__ReserveGroup: invalid line %d", request->Line.Line);
            return OS_ENOENT;
        }

        // A fixed line names a line of its controller. Some controllers count
        // their lines from 0 (InterruptLineOperations), so the system line to
        // reserve can differ from the requested one. The group keeps the
        // requested line, which the bus attachment names again.
        systemLine = request->Line.Line;
        if (request->Kind == InterruptSourceFixedLine) {
            if (!(request->Line.AcpiConform & INTERRUPT_ACPICONFORM_FIXED)) {
                WARNING("__ReserveGroup: fixed line %d has conform 0x%x without the fixed flag",
                        request->Line.Line, request->Line.AcpiConform);
                return OS_EINVALPARAMS;
            }

            status = InterruptLineSourceValidate(request->ControllerID, request->Line.Line, &systemLine);
            if (status != OS_EOK) {
                WARNING("__ReserveGroup: controller %u can't give fixed line %d: %u",
                        request->ControllerID, request->Line.Line, status);
                return status;
            }
        }

        flags |= request->Flags;
    }

    group = kmalloc(sizeof(struct __InterruptGroup) + (capacity * sizeof(struct __InterruptGroupVector)));
    if (group == NULL) {
        ERROR("__ReserveGroup: allocating a group of %u vectors failed", capacity);
        return OS_EOOM;
    }
    memset(group, 0, sizeof(struct __InterruptGroup) + (capacity * sizeof(struct __InterruptGroupVector)));
    
    // Handlers can run after the caller binds them and enables the group.
    atomic_init(&group->Enabled, 0);
    MutexConstruct(&group->Lock, MUTEX_FLAG_PLAIN);
    group->Listing = __InterruptGroupListed;
    group->Owner = InterruptCurrentOwner();
    group->KernelHandlers = kernelHandlers;
    group->OneShot = (request->Flags & INTERRUPT_ONESHOT) != 0;
    group->Kind = request->Kind;
    group->ControllerID = request->ControllerID;
    group->FixedLine = request->Line;
    group->LateWrites = lateWrites;

    // A candidate can be taken after enumeration. If it is busy, try the next one.
    // The vector IDs are stored without g_groupLock here. The group is not in the
    // list yet, so no other thread can find it.
    for (ordinal = 0; group->Count < capacity; ordinal++) {
        descriptor = (InterruptDescriptor_t) { 0 };
        vector = &group->Vectors[group->Count];
        
        if (request->Kind != InterruptSourceMessage) {
            descriptor.Line = systemLine;
            descriptor.Pin = request->Line.Pin;
            descriptor.AcpiConform = request->Line.AcpiConform;
            status = InterruptReserve(&descriptor, flags, &vector->Id);
        } else {
            if (ordinal >= available) {
                break;
            }
            
            status = InterruptReserveMessageController(
                controller,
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
            if (request->Kind == InterruptSourceMessage) {
                WARNING("__ReserveGroup: reserving message %u of controller %u failed: %u",
                        ordinal, request->ControllerID, status);
            } else {
                WARNING("__ReserveGroup: reserving line %d with flags 0x%x failed: %u",
                        systemLine, flags, status);
            }
            goto fail;
        }

        status = InterruptAttachGroupFlag(vector->Id, &group->Enabled);
        if (status != OS_EOK) {
            WARNING("__ReserveGroup: adding the group flag to id %u failed: %u", vector->Id, status);
            goto fail;
        }
        
        // Cleanup uses Count, so update it only after a reservation succeeds.
        group->Count++;
    }
    if (group->Count < request->Minimum) {
        WARNING("__ReserveGroup: message controller %u has %u free messages, but the minimum is %u",
                request->ControllerID, group->Count, request->Minimum);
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

    // Fill in the result before the lock is dropped. This thread is not counted
    // on the group, so another thread that guesses the handle could release and
    // free it from then on.
    result->Handle = group->Handle;
    result->Count = group->Count;
    result->Kind = group->Kind;

    group->Next = g_groups;
    g_groups = group;
    SpinlockReleaseIrq(&g_groupLock);
    return OS_EOK;
}

oserr_t
InterruptGroupBind(
    _In_ InterruptGroupCaller_t    caller,
    _In_ uuid_t                    handle,
    _In_ uint32_t                  index,
    _In_ InterruptResourceTable_t* resources)
{
    struct __InterruptGroup* group;
    oserr_t                  status;

    status = __BeginGroup(caller, handle, &group);
    if (status != OS_EOK) {
        return status;
    }

    if (index >= group->Count) {
        WARNING("InterruptGroupBind: group %u has no vector %u, it has %u", handle, index, group->Count);
        status = OS_EINVALPARAMS;
    } else if (atomic_load(&group->Enabled)) {
        WARNING("InterruptGroupBind: group %u is enabled", handle);
        status = OS_EBUSY;
    } else if (group->State != __InterruptGroupReady) {
        WARNING("InterruptGroupBind: group %u has an unfinished cleanup", handle);
        status = OS_EBUSY;
    } else if (group->Bus.State == __InterruptBusAttachmentClosed) {
        WARNING("InterruptGroupBind: the bus attachment of group %u is closed", handle);
        status = OS_EPERMISSIONS;
    } else {
        // The group holds the reference to the bus handler, so the reservation
        // only needs the pointer.
        status = InterruptBind(
            group->Vectors[index].Id,
            resources,
            group->Vectors[index].BusHandler
        );
    }
    
    __EndGroup(group);
    return status;
}

oserr_t
InterruptGroupGetMessage(
    _In_  InterruptGroupCaller_t caller,
    _In_  uuid_t                 handle,
    _In_  uint32_t               index,
    _Out_ InterruptMessage_t*    message)
{
    struct __InterruptGroup* group;
    oserr_t                  status;
    
    if (message == NULL) {
        WARNING("InterruptGroupGetMessage: missing message output for group %u", handle);
        return OS_EINVALPARAMS;
    }
    
    status = __BeginGroup(caller, handle, &group);
    if (status != OS_EOK) {
        return status;
    }
    
    if (index >= group->Count) {
        WARNING("InterruptGroupGetMessage: group %u has no vector %u, it has %u", handle, index, group->Count);
        status = OS_EINVALPARAMS;
    } else if (group->Kind != InterruptSourceMessage) {
        WARNING("InterruptGroupGetMessage: group %u has kind %u, which has no message", handle, group->Kind);
        status = OS_ENOTSUPPORTED;
    } else {
        if (group->State != __InterruptGroupReady) {
            WARNING("InterruptGroupGetMessage: group %u has an unfinished cleanup", handle);
            status = OS_EBUSY;
        } else if (group->Vectors[index].Id == UUID_INVALID) {
            WARNING("InterruptGroupGetMessage: vector %u of group %u is released", index, handle);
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
        group->State = __InterruptGroupCleanupPending;
    }

    return status;
}

static oserr_t
__ValidateGroupBindings(
    _In_ struct __InterruptGroup* group)
{
    oserr_t status;

    // Check every handler first. A missing binding must not leave a partly
    // enabled group.
    for (uint32_t i = 0; i < group->Count; i++) {
        status = InterruptCheckBound(group->Vectors[i].Id);
        if (status != OS_EOK) {
            return OS_EINVALPARAMS;
        }
    }
    return OS_EOK;
}

// Tells whether the group is one hardware line. Such a group has no other
// vector to wait for when it is enabled (__EnableGroup). A message group with
// one vector is not a line.
static int
__IsSingleLineGroup(
    _In_ const struct __InterruptGroup* group)
{
    return group->Kind != InterruptSourceMessage && group->Count == 1;
}

static oserr_t
__EnableGroup(
    _In_ struct __InterruptGroup* group)
{
    oserr_t status;

    if (atomic_load(&group->Enabled)) {
        return OS_EOK;
    }
    
    if (group->State != __InterruptGroupReady) {
        return OS_EBUSY;
    }

    // A closed attachment never opens again. Either the bus closed it, or the
    // bus process ended and the kernel removed its bus handlers. In both cases
    // nothing would acknowledge the upstream bus hardware any more.
    if (group->Bus.State == __InterruptBusAttachmentClosed) {
        return OS_EPERMISSIONS;
    }

    // All handlers must be ready before enabling the first vector.
    status = __ValidateGroupBindings(group);

    // The shared Enabled flag decides when handlers may run:
    // - A group of several vectors, and every message group, sets it last. No
    //   handler runs until all vectors are enabled. A message that arrives
    //   before that is an edge, so it is dropped and does not come again.
    // - A group of one line sets it before the line is turned on. A level line
    //   may be active already, and then fires as soon as it is on. Without
    //   the flag no handler would run, so nothing would silence the device,
    //   and the line would fire again at once. A CPU that takes this interrupt
    //   while it runs the enable would never get to set the flag.
    if (status == OS_EOK && __IsSingleLineGroup(group)) {
        atomic_store(&group->Enabled, 1);
    }
    for (uint32_t i = 0; status == OS_EOK && i < group->Count; i++) {
        status = InterruptSetEnabled(group->Vectors[i].Id, 1);
    }

    if (status != OS_EOK) {
        // Some controller entries may already be enabled. In a group of several
        // vectors the shared Enabled flag is still clear, so no handler runs
        // while we disable them again. In a group of one line the flag may be
        // set, but InterruptSetEnabled has cleared the entry's own Enabled and
        // waited for running handlers before it returned its error, so no
        // handler runs from here on. __DisableGroup clears the flag first.
        (void)__DisableGroup(group);
        return status;
    }

    // All vectors are enabled. Record that device messages may now arrive,
    // including after the group is disabled.
    group->EverEnabled = 1;
    atomic_store(&group->Enabled, 1);
    return OS_EOK;
}

// Finds the vector of an enabled one-shot user group, whose ArchIrqStateEnable
// is the driver's acknowledge (O4). Does not lock the group's mutex, so the
// acknowledge never waits behind another operation on the group, such as
// deviced's status call. The line would stay masked for as long as it waited.
// A one-shot group has exactly one vector, as every line group has
// (__ValidateGroupRequest). Returns 1 with the vector's reservation ID.
// A group that the caller may not use is not found, so that __BeginGroup refuses
// it with OS_EPERMISSIONS and nobody else can end the hold.
// The ID is used after the lock is dropped: if the group is released
// meanwhile, InterruptEndHold does not find it, and the release has ended
// the hold already.
// All fields are read under g_groupLock. The release stores the ID under the same
// lock. Owner, KernelHandlers and OneShot never change once the group is in the
// list, and Enabled is atomic. A vector without an ID was released, so it is not
// found. The enable then waits for the group like any other one.
static int
__FindHeldVector(
    _In_  InterruptGroupCaller_t caller,
    _In_  uuid_t                 handle,
    _Out_ uuid_t*                idOut)
{
    struct __InterruptGroup* group;
    int                      found = 0;

    if (InterruptGetActiveStatus()) {
        return 0;
    }

    SpinlockAcquireIrq(&g_groupLock);
    group = __FindGroup(handle);
    if (group != NULL && __CheckGroupCaller(group, caller) == OS_EOK && !group->KernelHandlers &&
        group->OneShot && atomic_load(&group->Enabled) && group->Vectors[0].Id != UUID_INVALID) {
        *idOut = group->Vectors[0].Id;
        found = 1;
    }
    SpinlockReleaseIrq(&g_groupLock);
    return found;
}

oserr_t
InterruptGroupSetEnabled(
    _In_ InterruptGroupCaller_t caller,
    _In_ uuid_t                 handle,
    _In_ int                    enable)
{
    struct __InterruptGroup* group;
    uuid_t                   heldVector;
    oserr_t                  status;

    if (enable != 0 && enable != 1) {
        return OS_EINVALPARAMS;
    }

    // An enable of an enabled one-shot group acknowledges its line. Any other
    // enable, also of a one-shot group that is not enabled yet, waits for the
    // group and enables it.
    if (enable && __FindHeldVector(caller, handle, &heldVector)) {
        return InterruptEndHold(heldVector);
    }
    
    status = __BeginGroup(caller, handle, &group);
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

    group->State = __InterruptGroupCleanupPending;
    
    // Try every vector even if an earlier one fails. CleanupPending blocks
    // binding and enabling until all mappings have been removed.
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
    // can retry disable or release to finish cleanup.
    if (status == OS_EOK) {
        group->State = __InterruptGroupReady;
    }
    return status;
}

oserr_t
InterruptGroupDisable(
    _In_ InterruptGroupCaller_t caller,
    _In_ uuid_t                 handle)
{
    struct __InterruptGroup* group;
    oserr_t                  status;

    status = __BeginGroup(caller, handle, &group);
    if (status != OS_EOK) {
        return status;
    }

    // Disable must wait for handlers and remove their mappings. Keep the group
    // locked across both steps so another thread cannot bind or enable it between
    // them. If stopping the controller fails, cleanup must finish before reuse.
    group->State = __InterruptGroupCleanupPending;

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

// Ends the operation of the caller, also on failure. No path that calls this
// calls __EndGroup as well.
oserr_t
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
    // its bus handler references if any step fails. The owner can retry an
    // ordinary release. After the owner ended, the group stays disabled.
    group->State = __InterruptGroupCleanupPending;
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

        // The acknowledge reads the ID without the group's mutex (__FindHeldVector).
        SpinlockAcquireIrq(&g_groupLock);
        group->Vectors[i].Id = UUID_INVALID;
        SpinlockReleaseIrq(&g_groupLock);
    }

    SpinlockAcquireIrq(&g_groupLock);
    link = &g_groups;
    // Every vector has been released or left disabled until reboot.
    while (*link != group) {
        link = &(*link)->Next;
    }
    *link = group->Next;
    group->Listing = __InterruptGroupReleased;
    SpinlockReleaseIrq(&g_groupLock);

    // All running handlers have finished, including those from an earlier
    // cleanup attempt. Drop the bus handler references so the bus can release
    // their mappings.
    for (i = 0; i < group->Count; i++) {
        InterruptBusHandlerPut(group->Vectors[i].BusHandler);
    }

    // Threads may still wait for this group. They see that it was released and
    // give up, and the last one frees it. Without any, it is freed here.
    __EndGroup(group);
    return OS_EOK;
}

oserr_t
InterruptGroupRelease(
    _In_ InterruptGroupCaller_t caller,
    _In_ uuid_t                 handle)
{
    struct __InterruptGroup* group;
    oserr_t                  status;

    status = __BeginGroup(caller, handle, &group);
    if (status != OS_EOK) {
        return status;
    }

    if (group->Bus.State == __InterruptBusAttachmentOpen) {
        // The bus must stop hardware writes and close its attachment before
        // the driver can release the group.
        __EndGroup(group);
        return OS_EBUSY;
    }

    // This ends the operation, so there is no __EndGroup here.
    return __ReleaseGroup(group, 0);
}
