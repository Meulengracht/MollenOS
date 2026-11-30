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
 * that register owners or look them up. dependency.c implements it. The
 * operations an owner provides are declared in dependency.h.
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
 * @brief Register the owner of one hardware dependency node.
 * Registration acquires nothing. The caller has checked that hostNode is an
 * enabled node of the bus's firmware tree and that operations has Acquire and
 * Release set. Devices that wait for this owner are not released here: the
 * caller calls PlatformWaitingRelease once all of its registrations are done,
 * so no device is released on a registration that is rolled back.
 *
 * @param bus Bus whose firmware tree contains hostNode.
 * @param hostNode Firmware node offset of the dependency node. This is the
 *                 offset itself, not a phandle and not a device ID.
 * @param operations Operations of the owner. Must stay valid until the owner
 *                   is unregistered.
 * @param context Passed to every operation of the owner.
 * @return OS_EOK, OS_EEXISTS when the node already has an owner, OS_EBUSY when
 *         the bus is being removed, or OS_EOOM.
 */
__EXTERN oserr_t
PlatformDependencyRegister(
    _In_ struct PlatformBus*                        bus,
    _In_ uint32_t                                   hostNode,
    _In_ const struct PlatformDependencyOperations* operations,
    _In_ void*                                      context);

/**
 * @brief Remove the owner of a dependency node once all of its tokens are
 * released. The caller frees the owner's context only after this succeeded.
 *
 * @param bus Bus that holds the owner.
 * @param hostNode Firmware node offset the owner was registered for.
 * @return OS_EOK when removed, OS_EBUSY while devices still hold tokens, or
 *         OS_ENOENT when the node has no owner.
 */
__EXTERN oserr_t
PlatformDependencyUnregister(
    _In_ struct PlatformBus* bus,
    _In_ uint32_t            hostNode);

#endif //!__DEVICED_PLATFORM_OWNERS_OWNER_LIST_H__
