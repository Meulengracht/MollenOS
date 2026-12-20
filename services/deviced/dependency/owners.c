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
 * Dependency owners.
 *
 * An owner registers its operations for one firmware node and one kind of
 * dependency, such as the clocks of a clock controller or the supply of a
 * regulator. DevicePrepare (consumer/prepare.c) then finds the owner of every
 * entry in a device's dependency plan here, by the node and the kind of the
 * entry. One node can have an owner for each kind: a block with clocks and
 * reset lines can have its clock owner and its reset owner. One list holds
 * the owners of the whole machine, and the dependency lock protects it.
 */

#include <ddk/utils.h>
#include <os/usched/mutex.h>
#include <stdlib.h>

#include <dependency/consumer/consumer.h>
#include <dependency/owners.h>

// The owners of every bus, and the lock declared in owners.h.
static struct DmDependencyOwner* g_owners;
static struct usched_mtx         g_dependencyLock;

void
DmDependencyInitialize(void)
{
    usched_mtx_init(&g_dependencyLock, USCHED_MUTEX_PLAIN);
    DmWaitingInitialize();
}

void
DmDependencyLock(void)
{
    usched_mtx_lock(&g_dependencyLock);
}

void
DmDependencyUnlock(void)
{
    usched_mtx_unlock(&g_dependencyLock);
}

static struct DmDependencyOwner*
__FindOwner(
    _In_ uint32_t                       node,
    _In_ enum FdtPlatformDependencyKind kind)
{
    struct DmDependencyOwner* owner;

    // Each controller has an entry per kind it serves, so the list is short
    // enough to search by firmware node and kind.
    for (owner = g_owners; owner != NULL; owner = owner->Next) {
        if (owner->Node == node && owner->Kind == kind) {
            return owner;
        }
    }
    return NULL;
}

struct DmDependencyOwner*
DmDependencyFindOwner(
    _In_ const struct FdtPlatformDependency* dependency)
{
    struct DmDependencyOwner* owner;

    owner = __FindOwner(dependency->NodeOffset, dependency->Kind);
    if (owner == NULL) {
        return NULL;
    }

    // An owner may handle only some selectors of its node. The rest have no
    // owner, exactly as if nothing had registered for the node.
    if (owner->Operations->Accepts != NULL &&
        !owner->Operations->Accepts(owner->Context, dependency)) {
        return NULL;
    }
    return owner;
}

uint32_t
DmDependencyUsers(
    _In_ uint32_t                       hostNode,
    _In_ enum FdtPlatformDependencyKind kind)
{
    struct DmDependencyOwner* owner;

    owner = __FindOwner(hostNode, kind);
    return owner == NULL ? 0 : owner->Users;
}

oserr_t
DmDependencyRegister(
    _In_ uint32_t                             hostNode,
    _In_ enum FdtPlatformDependencyKind       kind,
    _In_ const struct DmDependencyOperations* operations,
    _In_ void*                                context)
{
    struct DmDependencyOwner* owner;

    if (__FindOwner(hostNode, kind) != NULL) {
        WARNING("DmDependencyRegister: node %u already has a dependency owner of kind %u (%u)",
                hostNode, (uint32_t)kind, OS_EEXISTS);
        return OS_EEXISTS;
    }

    owner = calloc(1, sizeof(struct DmDependencyOwner));
    if (owner == NULL) {
        ERROR("DmDependencyRegister: node %u kind %u could not allocate its owner record (%u)",
              hostNode, (uint32_t)kind, OS_EOOM);
        return OS_EOOM;
    }

    owner->Node = hostNode;
    owner->Kind = kind;
    owner->Operations = operations;
    owner->Context = context;
    owner->Next = g_owners;
    g_owners = owner;
    return OS_EOK;
}

oserr_t
DmDependencyUnregister(
    _In_ uint32_t                       hostNode,
    _In_ enum FdtPlatformDependencyKind kind)
{
    struct DmDependencyOwner** link;
    struct DmDependencyOwner*  owner;

    // Walk with a pointer to each link so the matching entry can be unlinked
    // without tracking the previous node separately.
    for (link = &g_owners; *link != NULL; link = &(*link)->Next) {
        owner = *link;
        if (owner->Node != hostNode || owner->Kind != kind) {
            continue;
        }

        // A prepared device may need its owner long after DevicePrepare
        // returns. Keep the owner registered until every token is released.
        if (owner->Users) {
            WARNING("DmDependencyUnregister: node %u kind %u still has %u users (%u)",
                    hostNode, (uint32_t)kind, owner->Users, OS_EBUSY);
            return OS_EBUSY;
        }

        *link = owner->Next;
        free(owner);
        return OS_EOK;
    }
    return OS_ENOENT;
}
