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
 * The list of registered dependency owners, for the parts of the platform bus
 * that look owners up or register them with the bus lock already held.
 */

#ifndef __DEVICED_PLATFORM_DEPENDENCY_PRIVATE_H__
#define __DEVICED_PLATFORM_DEPENDENCY_PRIVATE_H__

#include "private.h"
#include "dependency.h"

/**
 * @brief Connects a firmware controller node to its runtime callbacks.
 * References counts completed requests that still need release. The callbacks
 * must stay registered until this count reaches zero.
 */
struct PlatformDependencyRegistration {
    struct PlatformDependencyRegistration*     Next;
    uint32_t                                   Node;
    uint32_t                                   References;
    const struct PlatformDependencyOperations* Operations;
    void*                                      Context;
};

/**
 * @brief Find the registration that handles one dependency entry.
 * The caller must hold Bus->Lock.
 *
 * @param bus Bus whose registrations are searched.
 * @param dependency Plan entry with node and selector.
 * @return The registration, or NULL when the node has no owner or its owner's
 *         Accepts callback rejects the selector.
 */
struct PlatformDependencyRegistration*
PlatformDependencyFindOwner(
    _In_ struct PlatformBus*                 bus,
    _In_ const struct FdtPlatformDependency* dependency);

/**
 * @brief Count completed requests that still hold one node's callbacks.
 * The caller must hold Bus->Lock.
 *
 * @param bus Bus whose registrations are searched.
 * @param hostNode Registered node offset.
 * @return The number of tokens not yet released, or zero without a registration.
 */
uint32_t
PlatformDependencyUsers(
    _In_ struct PlatformBus* bus,
    _In_ uint32_t            hostNode);

/**
 * @brief PlatformDependencyRegister for a caller that holds Bus->Lock and has
 * validated the node. Does not release waiting devices. The caller calls
 * PlatformWaitingReleaseLocked once all of its registrations are done, so no
 * device is released on a registration that is rolled back.
 */
oserr_t
PlatformDependencyRegisterLocked(
    _In_ struct PlatformBus*                        bus,
    _In_ uint32_t                                   hostNode,
    _In_ const struct PlatformDependencyOperations* operations,
    _In_ void*                                      context);

/**
 * @brief PlatformDependencyUnregister for a caller that holds Bus->Lock.
 */
oserr_t
PlatformDependencyUnregisterLocked(
    _In_ struct PlatformBus* bus,
    _In_ uint32_t            hostNode);

#endif //!__DEVICED_PLATFORM_DEPENDENCY_PRIVATE_H__
