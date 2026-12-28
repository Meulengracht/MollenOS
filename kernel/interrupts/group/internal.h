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
 * Private definitions shared only among files in kernel/interrupts/group/.
 */

#ifndef __VALI_INTERRUPTS_GROUP_INTERNAL_H__
#define __VALI_INTERRUPTS_GROUP_INTERNAL_H__

#include <arch/platform.h>
#include <debug.h>
#include <interrupts/group.h>
#include <interrupts/interrupts.h>
#include <interrupts_bus_handler/bus_handler.h>
#include <interrupts_controller/controller.h>
#include <interrupts_core/core.h>
#include <interrupts/resources.h>
#include <mutex.h>
#include <os/types/interrupt_bus.h>
#include <os/types/interrupt_controller.h>
#include <os/types/interrupt_group.h>
#include <spinlock.h>
#include <stdatomic.h>

#define INTERRUPT_GROUP_LIMIT INTERRUPT_BUS_MAX_VECTORS

/**
 * @brief A reserved interrupt and the address/data the device writes to signal it.
 * Id is the reservation, or UUID_INVALID once the vector was released. In a listed
 * group it changes only with both the Lock of the group and g_groupLock held, so
 * either of them is enough to read it.
 * BusHandlerHandle identifies the bus handler when a bus retries an attachment.
 * BusHandler holds the group's reference, so dispatch can call it without a lookup.
 */
struct __InterruptGroupVector {
    uuid_t                      Id;
    InterruptMessage_t          Message;
    uuid_t                      BusHandlerHandle;
    struct InterruptBusHandler* BusHandler;
};

/**
 * @brief State of a group's attachment to its parent bus.
 * None: no bus has attached to this group, and none has closed it.
 * Open: a bus has attached; BusID and DeviceID identify the attachment.
 * Closed: the bus closed the attachment, or the bus process ended. A delayed
 * attachment request cannot reopen a closed group, and bind/enable are refused.
 */
enum __InterruptBusAttachmentState {
    __InterruptBusAttachmentNone = 0,
    __InterruptBusAttachmentOpen,
    __InterruptBusAttachmentClosed
};

/**
 * @brief The attachment of a group to its bus, with the bus and the device.
 */
struct __InterruptBusAttachment {
    enum __InterruptBusAttachmentState State;
    uuid_t                             BusID;
    uuid_t                             DeviceID;
};

/**
 * @brief Cleanup state of a group's vectors.
 * Ready: normal operation.
 * CleanupPending: a disable or unbind left mappings or controller state to
 * clean up; binding and enabling are blocked until cleanup succeeds.
 */
enum __InterruptGroupState {
    __InterruptGroupReady = 0,
    __InterruptGroupCleanupPending
};

/**
 * @brief Says whether a group can still be found by its handle.
 * Listed: the group is in g_groups, or InterruptGroupCreate is about to add it.
 * Released: __ReleaseGroup has taken the group out of the list. Only the
 * threads that found it earlier still have a pointer to it.
 */
enum __InterruptGroupListing {
    __InterruptGroupListed = 0,
    __InterruptGroupReleased
};

/**
 * @brief A process's interrupt reservations and optional bus handlers.
 *
 * Lock lets one group operation run at a time. An operation that finds the
 * group in use waits for it. __BeginGroup takes Lock, and __EndGroup or
 * __ReleaseGroup gives it back. Lock guards every field that changes after the
 * group was created, except the ones that g_groupLock guards.
 *
 * Lifetime: Users counts the threads that have found the group and not let go
 * of it yet, also those that still wait for Lock. Listing says whether the
 * group was released. Both change only under g_groupLock. A released group is
 * freed by the last thread that lets go of it, so the memory stays valid for
 * every thread that waits for Lock. A thread lets go only after it has unlocked
 * Lock, as MutexUnlock still reads the mutex after another thread can take it.
 *
 * State blocks bind/enable when cleanup is incomplete. Enabled is
 * shared by all vectors so handlers start only after the entire group is ready.
 * A group of one line sets it before the line is turned on (__EnableGroup).
 * EverEnabled records whether late device messages might still target these
 * reservations. LateWrites is copied from the message controller when the group
 * is created, and says whether such late messages can still arrive after release.
 * Line groups have no message controller and keep it at Arrive, which they never
 * use. OneShot is copied from the request (INTERRUPT_ONESHOT). An ArchIrqStateEnable
 * of an enabled one-shot group is the driver's acknowledge, which reads it
 * under g_groupLock, without Lock (docs/interrupt-oneshot-design.md, O4).
 */
struct __InterruptGroup {
    struct __InterruptGroup*        Next;
    Mutex_t                         Lock;
    uint32_t                        Users;
    enum __InterruptGroupListing    Listing;
    uuid_t                          Handle;
    uuid_t                          Owner;
    uuid_t                          ControllerID;
    DeviceInterruptLine_t           FixedLine;
    struct __InterruptBusAttachment Bus;
    InterruptSourceKind_t           Kind;
    uint32_t                        Count;
    int                             KernelHandlers;
    int                             OneShot;
    enum __InterruptGroupState      State;
    int                             EverEnabled;
    InterruptMessageLateWrites_t    LateWrites;
    _Atomic(int)                    Enabled;
    struct __InterruptGroupVector   Vectors[];
};

/**
 * @brief Guards g_groups, the Users and Listing of every group, and changes of the
 * vector IDs of a listed group.
 * This is a spinlock. Hold it only to look a group up or to change these
 * fields. Never lock the mutex of a group, or do anything else that may wait,
 * while it is held. The other way round is fine: __WaitForGroup and
 * __ReleaseGroup take it with the mutex of their group held.
 *
 * No thread holds the mutexes of two groups. Every operation names one group,
 * and the cleanup after a process (reap.c) finishes with a group before it looks
 * for the next one. So two threads can never wait for each other's group.
 */
extern Spinlock_t               g_groupLock;
extern struct __InterruptGroup* g_groups;

struct __InterruptGroup*
__FindGroup(
    _In_ uuid_t handle);

/**
 * @brief Finds a group and waits until this thread may work on it.
 * End the operation with __EndGroup or __ReleaseGroup, exactly once.
 *
 * @param caller   Who asks. A process that may not use the group is refused at
 *                 once, so it never waits for a group of somebody else.
 * @param handle   Group handle.
 * @param groupOut Receives the group with its Lock held. Unchanged on failure.
 * @return OS_EOK, OS_EPERMISSIONS, OS_EINVALPARAMS in interrupt context, or
 *         OS_ENOENT if there is no such group, or if it was released while this
 *         thread waited.
 */
oserr_t
__BeginGroup(
    _In_  InterruptGroupCaller_t    caller,
    _In_  uuid_t                    handle,
    _Out_ struct __InterruptGroup** groupOut);

/**
 * @brief Waits for the Lock of a group that this thread is already counted on
 * (Users). __BeginGroup does this too. Only the cleanup after a process, which
 * finds its groups without a handle, calls it directly.
 *
 * @param group Group whose Users includes this thread. Must not be used any more
 *              when this fails.
 * @return OS_EOK with Lock held, or OS_ENOENT if the group was released while
 *         this thread waited. The thread is then no longer counted.
 */
oserr_t
__WaitForGroup(
    _In_ struct __InterruptGroup* group);

/**
 * @brief Ends an operation: unlocks the group and lets go of it. Frees a
 * released group when no other thread is left.
 *
 * @param group Group from __BeginGroup or __WaitForGroup. Must not be used any
 *              more.
 */
void
__EndGroup(
    _In_ struct __InterruptGroup* group);

/**
 * @brief Releases the vectors of a group and takes it out of the list.
 * This ends the operation of the caller on success and on failure, as
 * __EndGroup does. Never call __EndGroup after it.
 *
 * @param group Group from __BeginGroup or __WaitForGroup. Must not be used any
 *              more.
 * @param reap  Nonzero for the cleanup after the process of the group ended.
 * @return OS_EOK, or the cleanup error. The group then stays in the list, and
 *         the release can be tried again.
 */
oserr_t
__ReleaseGroup(
    _In_ struct __InterruptGroup* group,
    _In_ int                      reap);

#endif //!__VALI_INTERRUPTS_GROUP_INTERNAL_H__
