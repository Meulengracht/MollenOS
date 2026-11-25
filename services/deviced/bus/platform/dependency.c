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
 * controller or a regulator. DevicePrepare (prepare.c) then finds the owner of
 * every entry in a device's dependency plan here. The registrations live on
 * the bus, and Bus->Lock protects them.
 */

#include <ddk/utils.h>
#include <stdlib.h>

#include "private.h"
#include "dependency-private.h"
#include "waiting.h"

static struct PlatformDependencyRegistration*
__PlatformDependencyFind(
    _In_ struct PlatformBus* bus,
    _In_ uint32_t            node)
{
    struct PlatformDependencyRegistration* registration;

    // The caller must hold Bus->Lock. Each controller has one entry, so the
    // list is short enough to search by firmware node.
    for (registration = bus->Dependencies; registration != NULL; registration = registration->Next) {
        if (registration->Node == node) {
            return registration;
        }
    }
    return NULL;
}

struct PlatformDependencyRegistration*
PlatformDependencyFindOwner(
    _In_ struct PlatformBus*                 bus,
    _In_ const struct FdtPlatformDependency* dependency)
{
    struct PlatformDependencyRegistration* registration;

    registration = __PlatformDependencyFind(bus, dependency->NodeOffset);
    if (registration == NULL) {
        return NULL;
    }

    // An owner may handle only some selectors of its node. The rest have no
    // owner, exactly as if nothing had registered for the node.
    if (registration->Operations->Accepts != NULL &&
        !registration->Operations->Accepts(registration->Context, dependency)) {
        return NULL;
    }
    return registration;
}

uint32_t
PlatformDependencyUsers(
    _In_ struct PlatformBus* bus,
    _In_ uint32_t            hostNode)
{
    struct PlatformDependencyRegistration* registration;

    registration = __PlatformDependencyFind(bus, hostNode);
    return registration == NULL ? 0 : registration->References;
}

oserr_t
PlatformDependencyRegisterLocked(
    _In_ struct PlatformBus*                        bus,
    _In_ uint32_t                                   hostNode,
    _In_ const struct PlatformDependencyOperations* operations,
    _In_ void*                                      context)
{
    struct PlatformDependencyRegistration* registration;

    if (bus->Removing) {
        WARNING("PlatformDependencyRegister: node %u cannot register during bus removal (%u)",
                hostNode, OS_EBUSY);
        return OS_EBUSY;
    }

    if (__PlatformDependencyFind(bus, hostNode) != NULL) {
        WARNING("PlatformDependencyRegister: node %u already has dependency callbacks (%u)",
                hostNode, OS_EEXISTS);
        return OS_EEXISTS;
    }

    registration = calloc(1, sizeof(struct PlatformDependencyRegistration));
    if (registration == NULL) {
        ERROR("PlatformDependencyRegister: node %u could not allocate dependency state (%u)",
              hostNode, OS_EOOM);
        return OS_EOOM;
    }

    registration->Node = hostNode;
    registration->Operations = operations;
    registration->Context = context;
    registration->Next = bus->Dependencies;
    bus->Dependencies = registration;
    return OS_EOK;
}

oserr_t
PlatformDependencyUnregisterLocked(
    _In_ struct PlatformBus* bus,
    _In_ uint32_t            hostNode)
{
    struct PlatformDependencyRegistration** link;
    struct PlatformDependencyRegistration*  registration;

    // Walk with a pointer to each link so the matching entry can be unlinked
    // without tracking the previous node separately.
    for (link = &bus->Dependencies; *link != NULL; link = &(*link)->Next) {
        registration = *link;
        if (registration->Node != hostNode) {
            continue;
        }

        // A prepared device may need these callbacks long after its setup
        // request returns. Keep them registered until every token is released.
        if (registration->References) {
            WARNING("PlatformDependencyUnregister: node %u still has %u dependency references (%u)",
                    hostNode, registration->References, OS_EBUSY);
            return OS_EBUSY;
        }

        *link = registration->Next;
        free(registration);
        return OS_EOK;
    }
    return OS_ENOENT;
}

oserr_t
PlatformDependencyRegister(
    _In_ struct PlatformBus*                        bus,
    _In_ uint32_t                                   hostNode,
    _In_ const struct PlatformDependencyOperations* operations,
    _In_ void*                                      context)
{
    const struct FdtResources* node = FdtTreeNode(bus->Tree, hostNode);
    oserr_t                    status;

    // The callbacks and firmware node cannot change here, so validate them
    // before taking the lock. Report a disabled controller as absent. Invalid
    // callbacks and malformed nodes are caller errors.
    if (operations == NULL || operations->Acquire == NULL || operations->Release == NULL) {
        ERROR("PlatformDependencyRegister: node %u has invalid dependency callbacks (%u)",
              hostNode, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    if (node == NULL || node->Malformed || node->ParentMalformed) {
        ERROR("PlatformDependencyRegister: node %u is missing or malformed (%u)",
              hostNode, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    if (node->Disabled || node->ParentDisabled) {
        TRACE("PlatformDependencyRegister: node %u or its parent is disabled", hostNode);
        return OS_ENOENT;
    }

    // Registration and device preparation share this lock, so callbacks cannot
    // disappear between a dependency lookup and its reference-count update.
    usched_mtx_lock(&bus->Lock);
    status = PlatformDependencyRegisterLocked(bus, hostNode, operations, context);
    if (status == OS_EOK) {
        // Devices that waited only for this node can now go to their drivers.
        PlatformWaitingReleaseLocked(bus);
    }
    usched_mtx_unlock(&bus->Lock);
    return status;
}

oserr_t
PlatformDependencyUnregister(
    _In_ struct PlatformBus* bus,
    _In_ uint32_t            hostNode)
{
    oserr_t status;

    usched_mtx_lock(&bus->Lock);
    status = PlatformDependencyUnregisterLocked(bus, hostNode);
    usched_mtx_unlock(&bus->Lock);
    return status;
}
