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
 * Process-exit cleanup for interrupt groups and attached bus handlers.
 */

#include "internal.h"

/**
 * @brief The two kinds of group that the cleanup after a process looks for.
 * Created: groups the process made itself. Their handlers run from its pages.
 * Attached: groups of other processes attached to the process as their bus.
 * They call the bus handlers, which run from the pages of the process.
 */
enum __ProcessGroupKind {
    __ProcessGroupCreated,
    __ProcessGroupAttached
};

static int
__IsProcessGroup(
    _In_ const struct __InterruptGroup* group,
    _In_ uuid_t                         process,
    _In_ enum __ProcessGroupKind        kind)
{
    // Kernel handler groups run kernel code, so they never use process pages.
    if (kind == __ProcessGroupCreated) {
        return group->Owner == process && !group->KernelHandlers;
    }

    // A group of the process itself that is still here failed its release.
    // That release already closed its shared enable flag.
    return group->Bus.BusID == process && group->Bus.State != __InterruptBusAttachmentClosed &&
        group->Owner != process;
}

// Find the group of the given kind with the lowest handle above cursor, and
// count this thread on it (Users). The caller then waits for it with
// __WaitForGroup. Group handles are never reused and only grow, so a walk in
// handle order sees each group once, even when the list changes between two
// calls. Returns OS_ENOENT when no group is left.
static oserr_t
__BeginNextProcessGroup(
    _In_  uuid_t                    process,
    _In_  enum __ProcessGroupKind   kind,
    _In_  uuid_t                    cursor,
    _Out_ struct __InterruptGroup** groupOut)
{
    struct __InterruptGroup* group;
    struct __InterruptGroup* next = NULL;
    oserr_t                  status = OS_EOK;

    SpinlockAcquireIrq(&g_groupLock);
    for (group = g_groups; group != NULL; group = group->Next) {
        if (__IsProcessGroup(group, process, kind) && group->Handle > cursor &&
            (next == NULL || group->Handle < next->Handle)) {
            next = group;
        }
    }

    if (next == NULL) {
        status = OS_ENOENT;
    } else {
        next->Users++;
        *groupOut = next;
    }
    SpinlockReleaseIrq(&g_groupLock);
    return status;
}

// The bus process of this group ended. Stop the group and remove the bus
// handlers from its vectors. The group stays with its owner, reserved and
// disabled, with its handlers still bound. The caller has locked the group.
static oserr_t
__DetachEndedBus(
    _In_ struct __InterruptGroup* group)
{
    oserr_t  current;
    oserr_t  status = OS_EOK;
    int      detached;
    uint32_t i;

    // Close the shared enable flag first. From here on, dispatch calls neither
    // the device handlers nor the bus handlers of this group.
    atomic_store(&group->Enabled, 0);
    for (i = 0; i < group->Count; i++) {
        if (group->Vectors[i].Id == UUID_INVALID) {
            continue;
        }

        current = InterruptDetachBusHandler(group->Vectors[i].Id, &detached);
        if (current != OS_EOK) {
            status = current;
        }

        // Keep the reference only when nothing was changed. The bus handler
        // then stays without mappings, and this closed group never calls it.
        if (!detached) {
            continue;
        }
        InterruptBusHandlerPut(group->Vectors[i].BusHandler);
        group->Vectors[i].BusHandler = NULL;
    }

    // Close the attachment even after a failure. The ended bus cannot close
    // it any more. Closing lets the owner release the group, and makes bind,
    // enable and a new attachment fail.
    group->Bus.State = __InterruptBusAttachmentClosed;
    return status;
}

// Run one cleanup step over every group of the given kind, and count the
// groups done and the groups whose cleanup failed. Each failure is logged once.
static void
__CleanupProcessGroups(
    _In_    uuid_t                  process,
    _In_    enum __ProcessGroupKind kind,
    _InOut_ unsigned int*           doneOut,
    _InOut_ unsigned int*           failedOut)
{
    struct __InterruptGroup* group;
    uuid_t                   cursor = UUID_INVALID;
    uuid_t                   handle;
    oserr_t                  status;

    for (;;) {
        status = __BeginNextProcessGroup(process, kind, cursor, &group);
        if (status == OS_ENOENT) {
            return;
        }

        // Another thread may be working on the group: the bus of an ended driver,
        // or the live owner of an attached group. Those operations never wait
        // for this thread, and no new group of this kind can appear (the process
        // cannot create or attach any more), so the wait and the walk end.
        handle = group->Handle;
        cursor = handle;
        status = __WaitForGroup(group);
        if (status != OS_EOK) {
            // The other thread released the group, so there is nothing left to
            // clean up. Go on with the next one.
            TRACE("InterruptReleaseProcess: group %u of process %u was released meanwhile", handle, process);
            continue;
        }

        // The operation we waited for may have closed the attachment to the
        // ended bus. The group then needs no cleanup any more.
        if (!__IsProcessGroup(group, process, kind)) {
            TRACE("InterruptReleaseProcess: group %u left process %u meanwhile", handle, process);
            __EndGroup(group);
            continue;
        }

        if (kind == __ProcessGroupCreated) {
            // The process cannot say what its device may still send. Treat its
            // message slots as used, even if no enable was recorded.
            // __ReleaseGroup ends the operation, so there is no __EndGroup here.
            group->EverEnabled = 1;
            status = __ReleaseGroup(group, 1);
            if (status != OS_EOK) {
                ERROR("InterruptReleaseProcess: releasing group %u of process %u failed: %u",
                      handle, process, status);
            }
        } else {
            status = __DetachEndedBus(group);
            __EndGroup(group);
            if (status != OS_EOK) {
                ERROR("InterruptReleaseProcess: detaching ended bus %u from group %u failed: %u",
                      process, handle, status);
            }
        }

        if (status != OS_EOK) {
            (*failedOut)++;
        } else {
            (*doneOut)++;
        }
    }
}

void
InterruptReleaseProcess(
    _In_ uuid_t process)
{
    unsigned int groupsReleased = 0;
    unsigned int groupsDetached = 0;
    unsigned int callbacksReleased = 0;
    unsigned int callbackFailures = 0;
    unsigned int failures = 0;

    // The order keeps the kernel from calling into pages of the process once
    // they are unmapped:
    // 1. The groups of the process. Their handlers run from its pages, and
    //    their vectors may hold references to its own bus handlers.
    // 2. The groups of other processes attached to the process as their bus.
    //    After this step nothing calls its bus handlers.
    // 3. The bus handlers. Release needs every group reference gone, and
    //    unmapping a bus handler while a group could still call it would fault.
    __CleanupProcessGroups(process, __ProcessGroupCreated, &groupsReleased, &failures);
    __CleanupProcessGroups(process, __ProcessGroupAttached, &groupsDetached, &failures);
    InterruptBusHandlerReleaseProcess(process, &callbacksReleased, &callbackFailures);
    failures += callbackFailures;

    // Stay quiet for the many processes that hold no interrupts.
    if (groupsReleased == 0 && groupsDetached == 0 && callbacksReleased == 0 && failures == 0) {
        return;
    }
    DEBUG("InterruptReleaseProcess: process %u: released %u groups and %u bus callbacks, "
          "disabled %u groups of other processes, %u failures",
          process, groupsReleased, callbacksReleased, groupsDetached, failures);
}
