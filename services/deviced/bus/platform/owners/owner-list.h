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
 * dependency.c implements it next to the functions of dependency.h, which
 * take the bus lock themselves.
 */

#ifndef __DEVICED_PLATFORM_OWNERS_OWNER_LIST_H__
#define __DEVICED_PLATFORM_OWNERS_OWNER_LIST_H__

#include <bus/platform/records.h>
#include <bus/platform/owners/dependency.h>

/**
 * @brief One registered owner: the firmware node it handles and its operations.
 * Users counts the tokens that Acquire returned and Release has not consumed
 * yet. The owner must stay registered until this count reaches zero.
 */
struct PlatformDependencyOwner {
    struct PlatformDependencyOwner*            Next;
    uint32_t                                   Node;
    uint32_t                                   Users;
    const struct PlatformDependencyOperations* Operations;
    void*                                      Context;
};

/**
 * @brief Find the owner that handles one dependency entry.
 * The caller must hold Bus->Lock.
 *
 * @param bus Bus whose owners are searched.
 * @param dependency Plan entry with node and selector.
 * @return The owner, or NULL when the node has none or the owner's Accepts
 *         callback rejects the selector.
 */
__EXTERN struct PlatformDependencyOwner*
PlatformDependencyFindOwner(
    _In_ struct PlatformBus*                 bus,
    _In_ const struct FdtPlatformDependency* dependency);

/**
 * @brief Count the tokens of one node's owner that are not released yet.
 * The caller must hold Bus->Lock.
 *
 * @param bus Bus whose owners are searched.
 * @param hostNode Registered node offset.
 * @return The number of tokens not yet released, or zero when the node has no owner.
 */
__EXTERN uint32_t
PlatformDependencyUsers(
    _In_ struct PlatformBus* bus,
    _In_ uint32_t            hostNode);

/**
 * @brief PlatformDependencyRegister for a caller that holds Bus->Lock and has
 * validated the node. Does not release waiting devices. The caller calls
 * PlatformWaitingReleaseLocked once all of its registrations are done, so no
 * device is released on a registration that is rolled back.
 */
__EXTERN oserr_t
PlatformDependencyRegisterLocked(
    _In_ struct PlatformBus*                        bus,
    _In_ uint32_t                                   hostNode,
    _In_ const struct PlatformDependencyOperations* operations,
    _In_ void*                                      context);

/**
 * @brief PlatformDependencyUnregister for a caller that holds Bus->Lock.
 */
__EXTERN oserr_t
PlatformDependencyUnregisterLocked(
    _In_ struct PlatformBus* bus,
    _In_ uint32_t            hostNode);

#endif //!__DEVICED_PLATFORM_OWNERS_OWNER_LIST_H__
