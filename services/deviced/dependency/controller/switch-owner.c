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
 * The owner that counts the users of numbered switches of a controller: its
 * reset lines (reset-owner.c) and its power domains (power-domain-owner.c).
 * Both kinds work the same way, and only the request to the driver differs.
 * That request is the Switch function of the set.
 *
 * The node behind an enabled controller gets one dependency owner of the
 * set's kind (FdtPlatformReset or FdtPlatformPower).
 *
 * Use counts:
 * Each number counts its users. The first acquire switches it on (a reset
 * line is deasserted, a power domain enabled), later acquires only count.
 * The last release switches it off (a reset line is asserted, a power domain
 * disabled), earlier releases only count. So a number that two devices hold
 * stays on until both have let it go. A failed request leaves the count as it
 * was: a failed first acquire hands out no token, and a failed last release
 * keeps the token valid so deviced can try the release again.
 *
 * A reset of a device (DeviceReset) is the release and acquire of its reset
 * entries (DmConsumerReset in consumer/prepare.c). When a second device holds
 * the same line, the release only counts down, so the line does not go
 * through reset.
 *
 * A number is switched off only after deviced switched it on. A reset line
 * or power domain that the boot firmware left on stays that way until its
 * first user comes, because nothing asks the driver before that.
 *
 * Every operation holds the controller's OperationLock, which protects the
 * slots of both sets (record.h), so the first-user check, the switch and the
 * count stay one unit.
 */

#include <ddk/utils.h>

#include <dependency/controller/calls.h>
#include <dependency/controller/record.h>
#include <dependency/owners.h>

// Finds the slot of a number that is in use, or takes a free slot for it.
// Returns NULL when every slot holds another number.
static struct DmControllerSwitch*
__SwitchSlot(
    _In_ struct DmControllerSwitchSet* set,
    _In_ uint32_t                      number)
{
    struct DmControllerSwitch* unused = NULL;

    for (uint32_t i = 0; i < DM_CONTROLLER_MAX_SWITCHES; i++) {
        struct DmControllerSwitch* slot = &set->Switches[i];

        if (slot->State != DmControllerSwitchFree && slot->Number == number) {
            return slot;
        }
        if (slot->State == DmControllerSwitchFree && unused == NULL) {
            unused = slot;
        }
    }

    // Taking a free slot here is harmless, because a failed first acquire
    // leaves the slot free again.
    if (unused != NULL) {
        unused->Number = number;
        unused->State = DmControllerSwitchFree;
    }
    return unused;
}

// Tells whether a dependency names a number of this set. Needs no lock.
static int
__SwitchSelects(
    _In_ const struct DmControllerSwitchSet* set,
    _In_ const struct FdtPlatformDependency* dependency)
{
    return dependency->Kind == set->Kind && dependency->ArgumentCount == 1;
}

// The owner's Accepts. DmDependencyFindOwner calls it with the dependency
// lock held, which protects State.
static int
__SwitchAccepts(
    _In_ void*                               context,
    _In_ const struct FdtPlatformDependency* dependency)
{
    struct DmControllerSwitchSet* set = context;

    if (set->Controller->State != DmControllerWorking) {
        return 0;
    }
    return __SwitchSelects(set, dependency);
}

// The acquire of a number. Needs OperationLock, see __SwitchAcquire.
static oserr_t
__SwitchAcquireLocked(
    _In_  struct DmControllerSwitchSet*       set,
    _In_  const struct FdtPlatformDependency* dependency,
    _Out_ void**                              token)
{
    struct DmControllerSwitch* slot;
    uint32_t                   number;
    oserr_t                    status;

    if (!DmControllerIsWorking(set->Controller)) {
        return OS_ENOTCONNECTED;
    }

    if (!__SwitchSelects(set, dependency)) {
        ERROR("__SwitchAcquire: node %u does not handle this dependency as a %s", set->Node, set->Name);
        return OS_ENOTSUPPORTED;
    }

    number = dependency->Arguments[0];
    slot = __SwitchSlot(set, number);
    if (slot == NULL) {
        ERROR("__SwitchAcquire: node %u has more than %u of its %ss in use",
              set->Node, (uint32_t)DM_CONTROLLER_MAX_SWITCHES, set->Name);
        return OS_ENOTSUPPORTED;
    }

    if (slot->Users == UINT32_MAX) {
        ERROR("__SwitchAcquire: node %u %s %u has too many users", set->Node, set->Name, number);
        return OS_EOVERFLOW;
    }

    // Only the first user switches the number on. Later users share it. The
    // slot leaves DmControllerSwitchFree only once the driver has answered
    // OS_EOK.
    if (slot->State == DmControllerSwitchFree) {
        // A driver reads OS_ENOTSUPPORTED from an owner as "the owner cannot
        // do that". A driver failing a request with that code has failed,
        // so DmOwnerDriverResult reports OS_EDEVFAULT.
        status = set->Switch(set->Controller, number, 1);
        if (status != OS_EOK) {
            status = DmOwnerDriverResult(status);
            ERROR("__SwitchAcquire: node %u %s %u could not be switched on (%u)",
                  set->Node, set->Name, number, status);
            return status;
        }
        slot->State = DmControllerSwitchOn;
    }

    slot->Users++;
    *token = slot;
    return OS_EOK;
}

static oserr_t
__SwitchAcquire(
    _In_  void*                               context,
    _In_  const struct FdtPlatformDependency* dependency,
    _Out_ void**                              token)
{
    struct DmControllerSwitchSet* set = context;
    oserr_t                       status;

    usched_mtx_lock(&set->Controller->OperationLock);
    status = __SwitchAcquireLocked(set, dependency, token);
    usched_mtx_unlock(&set->Controller->OperationLock);
    return status;
}

// The release of a number. Needs OperationLock, see __SwitchRelease.
static oserr_t
__SwitchReleaseLocked(
    _In_ struct DmControllerSwitchSet* set,
    _In_ struct DmControllerSwitch*    slot)
{
    oserr_t status;

    // The last user switches the number off again.
    if (slot->Users == 1 && DmControllerIsWorking(set->Controller)) {
        // The release passes the driver's code on unchanged. It only decides
        // whether the token stays for a retry.
        status = set->Switch(set->Controller, slot->Number, 0);

        // A gone driver cannot switch the number off any more. Finish the
        // release so the consumer can stop. Other errors keep the token for
        // a retry.
        if (status != OS_EOK && DmControllerIsWorking(set->Controller)) {
            ERROR("__SwitchRelease: node %u %s %u could not be switched off (%u)",
                  set->Node, set->Name, slot->Number, status);
            return status;
        }
    }

    slot->Users--;
    if (slot->Users == 0) {
        slot->State = DmControllerSwitchFree;
    }
    return OS_EOK;
}

static oserr_t
__SwitchRelease(
    _In_ void* context,
    _In_ void* token)
{
    struct DmControllerSwitchSet* set = context;
    oserr_t                       status;

    usched_mtx_lock(&set->Controller->OperationLock);
    status = __SwitchReleaseLocked(set, token);
    usched_mtx_unlock(&set->Controller->OperationLock);
    return status;
}

static const struct DmDependencyOperations g_controllerSwitchOperations = {
    .Acquire = __SwitchAcquire,
    .Release = __SwitchRelease,
    .Accepts = __SwitchAccepts
};

void
DmControllerSwitchesInitialize(
    _Out_ struct DmControllerSwitchSet* set,
    _In_  struct DmController*          controller,
    _In_  enum FdtPlatformDependencyKind kind,
    _In_  const char*                   name,
    _In_  oserr_t                     (*switchOn)(struct DmController* controller, uint32_t number, int on))
{
    set->Controller = controller;
    set->Kind = kind;
    set->Name = name;
    set->Switch = switchOn;
    set->Node = FDT_CONTROLLER_NONE;
}

oserr_t
DmControllerSwitchesRegister(
    _In_ struct DmControllerSwitchSet* set,
    _In_ uint32_t                      node)
{
    oserr_t status;

    status = DmDependencyRegister(node, set->Kind, &g_controllerSwitchOperations, set);
    if (status != OS_EOK) {
        ERROR("DmControllerSwitchesRegister: node %u could not be registered for its %ss (%u)",
              node, set->Name, status);
        return status;
    }

    set->Node = node;
    return OS_EOK;
}

uint32_t
DmControllerSwitchesUsers(
    _In_ const struct DmControllerSwitchSet* set)
{
    if (set->Node == FDT_CONTROLLER_NONE) {
        return 0;
    }
    return DmDependencyUsers(set->Node, set->Kind);
}

oserr_t
DmControllerSwitchesUnregister(
    _In_ struct DmControllerSwitchSet* set)
{
    uint32_t node = set->Node;
    uint32_t users;
    oserr_t  status;

    if (node == FDT_CONTROLLER_NONE) {
        return OS_EOK;
    }

    // A registration points into the controller record, so a node that
    // still has users must keep both. A driver that disables its controller
    // too early ends up here, which is why this is a warning.
    users = DmDependencyUsers(node, set->Kind);
    if (users != 0) {
        WARNING("DmControllerSwitchesUnregister: node %u still has %u users of its %ss (%u)",
                node, users, set->Name, OS_EBUSY);
        return OS_EBUSY;
    }

    status = DmDependencyUnregister(node, set->Kind);
    if (status != OS_EOK && status != OS_ENOENT) {
        ERROR("DmControllerSwitchesUnregister: node %u could not be unregistered for its %ss (%u)",
              node, set->Name, status);
        return status;
    }

    // OS_ENOENT means the node has no registration. Nothing points into the
    // record for it, so the record forgets it as well.
    if (status == OS_ENOENT) {
        WARNING("DmControllerSwitchesUnregister: node %u was not registered for its %ss", node, set->Name);
    }
    set->Node = FDT_CONTROLLER_NONE;
    return OS_EOK;
}
