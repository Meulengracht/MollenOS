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
 * Dependency owners of the platform bus.
 *
 * An owner registers its operations for one firmware node, such as a clock
 * controller or a regulator. DevicePrepare (requests/prepare.c) then finds
 * the owner of every entry in a device's dependency plan here. The owners
 * are kept on the bus, and Bus->Lock protects them.
 */

#include <ddk/utils.h>
#include <stdlib.h>

#include <bus/platform/records.h>
#include <bus/platform/owners/owner-list.h>

static struct PlatformDependencyOwner*
__FindNodeOwner(
    _In_ struct PlatformBus* bus,
    _In_ uint32_t            node)
{
    struct PlatformDependencyOwner* owner;

    // Each controller has one entry, so the
    // list is short enough to search by firmware node.
    for (owner = bus->Owners; owner != NULL; owner = owner->Next) {
        if (owner->Node == node) {
            return owner;
        }
    }
    return NULL;
}

struct PlatformDependencyOwner*
PlatformDependencyFindOwner(
    _In_ struct PlatformBus*                 bus,
    _In_ const struct FdtPlatformDependency* dependency)
{
    struct PlatformDependencyOwner* owner;

    owner = __FindNodeOwner(bus, dependency->NodeOffset);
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
PlatformDependencyUsers(
    _In_ struct PlatformBus* bus,
    _In_ uint32_t            hostNode)
{
    struct PlatformDependencyOwner* owner;

    owner = __FindNodeOwner(bus, hostNode);
    return owner == NULL ? 0 : owner->Users;
}

oserr_t
PlatformDependencyRegister(
    _In_ struct PlatformBus*                        bus,
    _In_ uint32_t                                   hostNode,
    _In_ const struct PlatformDependencyOperations* operations,
    _In_ void*                                      context)
{
    struct PlatformDependencyOwner* owner;

    if (bus->State == PlatformBusRemoving) {
        WARNING("PlatformDependencyRegister: node %u cannot register during bus removal (%u)",
                hostNode, OS_EBUSY);
        return OS_EBUSY;
    }

    if (__FindNodeOwner(bus, hostNode) != NULL) {
        WARNING("PlatformDependencyRegister: node %u already has a dependency owner (%u)",
                hostNode, OS_EEXISTS);
        return OS_EEXISTS;
    }

    owner = calloc(1, sizeof(struct PlatformDependencyOwner));
    if (owner == NULL) {
        ERROR("PlatformDependencyRegister: node %u could not allocate its owner record (%u)",
              hostNode, OS_EOOM);
        return OS_EOOM;
    }

    owner->Node = hostNode;
    owner->Operations = operations;
    owner->Context = context;
    owner->Next = bus->Owners;
    bus->Owners = owner;
    return OS_EOK;
}

oserr_t
PlatformDependencyUnregister(
    _In_ struct PlatformBus* bus,
    _In_ uint32_t            hostNode)
{
    struct PlatformDependencyOwner** link;
    struct PlatformDependencyOwner*  owner;

    // Walk with a pointer to each link so the matching entry can be unlinked
    // without tracking the previous node separately.
    for (link = &bus->Owners; *link != NULL; link = &(*link)->Next) {
        owner = *link;
        if (owner->Node != hostNode) {
            continue;
        }

        // A prepared device may need its owner long after DevicePrepare
        // returns. Keep the owner registered until every token is released.
        if (owner->Users) {
            WARNING("PlatformDependencyUnregister: node %u still has %u users (%u)",
                    hostNode, owner->Users, OS_EBUSY);
            return OS_EBUSY;
        }

        *link = owner->Next;
        free(owner);
        return OS_EOK;
    }
    return OS_ENOENT;
}
