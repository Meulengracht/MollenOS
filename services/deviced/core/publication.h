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
 *
 * Registers related devices before allowing their drivers to start.
 */

#ifndef __DEVICED_PUBLICATION_H__
#define __DEVICED_PUBLICATION_H__

#include <device-bus.h>

struct __DmPublicationEntry;

enum DmPublicationState {
    // Descriptions may be added, but no drivers may bind yet. A zeroed group
    // starts here. DmPublicationFinish leaves it. A completed removal returns
    // here.
    DmPublicationCollecting = 0,
    // All descriptions are registered. DMA routes are not all registered yet.
    // DmPublicationPrepareDma moves to DmPublicationDmaReady once every entry
    // has its route.
    DmPublicationReady,
    // All descriptions and their DMA routes are registered, so drivers may
    // bind. DmPublicationEnableBinding enables them.
    DmPublicationDmaReady,
    // Entries are being removed; no additions or binding until the group is
    // empty. DmPublicationRemove enters it, and returns to
    // DmPublicationCollecting once the group is empty.
    DmPublicationRemoving
};

/**
 * @brief Keeps related device entries in the order they were added.
 * Start with a zeroed group. Add parents before their children, then finish the
 * group before enabling driver binding. Removal follows the opposite order.
 * Successful removal returns the empty group to Collecting for reuse.
 * The owner must keep saved ID locations and device callback state alive until
 * removal finishes, and must not change IDs or remove these entries independently.
 * Calls for one group must be made one at a time, without holding locks used by
 * the device callbacks.
 */
struct DmPublicationGroup {
    struct __DmPublicationEntry* First;
    struct __DmPublicationEntry* Last;
    enum DmPublicationState      State;
};

/**
 * @brief Tell whether the group has every description registered and is not
 * being removed, whether or not its DMA routes are registered yet.
 *
 * @param group The publication group.
 * @return Non-zero in DmPublicationReady and DmPublicationDmaReady.
 */
static inline int
DmPublicationIsFinished(
    _In_ const struct DmPublicationGroup* group)
{
    return group->State == DmPublicationReady || group->State == DmPublicationDmaReady;
}

/**
 * @brief Registers a description without starting its driver and saves its ID.
 * The registry owns the description only on success. The group remembers the ID
 * location and clears it after successful removal; keep that location alive.
 *
 * @param group Group still accepting descriptions.
 * @param registration Description and optional request callbacks to register.
 * @param allowBinding Whether this entry may be matched to a driver later.
 * @param deviceId Receives the ID. Must contain UUID_INVALID before adding.
 * @return OS_EOK on success; failure leaves ownership and the saved ID unchanged.
 */
__EXTERN oserr_t
DmPublicationAdd(
    _InOut_ struct DmPublicationGroup*    group,
    _In_    const DmDeviceRegistration_t* registration,
    _In_    int                           allowBinding,
    _InOut_ uuid_t*                       deviceId);

/**
 * @brief Lets an entry that was added without binding be matched with a driver
 * when the group enables binding.
 * @param group Group still accepting descriptions.
 * @param deviceId ID saved by DmPublicationAdd.
 * @return OS_EOK, OS_EBUSY when the group no longer collects, or OS_ENOENT
 *         when the group has no entry with that ID.
 */
/**
 * @brief Add a device to a group from a description that the caller keeps.
 *
 * The group gets its own copy of the description and of the name, so the
 * caller's description may be a local variable or part of a longer-lived
 * record. The registry frees both copies when the device is destroyed. When
 * the call fails nothing is kept, and the caller has nothing to free.
 *
 * @param group Publication group that is still collecting descriptions.
 * @param registration Kind, description and bus operations as for
 *                     DmPublicationAdd. The description's Length must be the
 *                     size of the whole structure it starts, because that
 *                     many bytes are copied. Its identification strings are
 *                     not copied.
 * @param name Name of the device. It becomes the description string of the copy.
 * @param allowBinding Nonzero if a driver may be bound once the group enables
 *                     binding.
 * @param deviceId Receives the ID. Must hold UUID_INVALID on entry, and its
 *                 storage must stay in place until the group is removed.
 * @return OS_EOK, OS_EINVALPARAMS for a Length shorter than Device_t, OS_EOOM
 *         if a copy cannot be allocated, or the error of DmPublicationAdd.
 */
__EXTERN oserr_t
DmPublicationAddCopy(
    _InOut_ struct DmPublicationGroup*    group,
    _In_    const DmDeviceRegistration_t* registration,
    _In_    const char*                   name,
    _In_    int                           allowBinding,
    _InOut_ uuid_t*                       deviceId);

__EXTERN oserr_t
DmPublicationAllowBinding(
    _InOut_ struct DmPublicationGroup* group,
    _In_    uuid_t                     deviceId);

/**
 * @brief Marks the complete set of descriptions as ready for driver matching.
 *
 * @param group Group that has received every description.
 * @return OS_EOK on success, or OS_EBUSY if adding descriptions has ended.
 */
__EXTERN oserr_t
DmPublicationFinish(
    _InOut_ struct DmPublicationGroup* group);

/**
 * @brief Register DMA routes for every device in the group before any driver starts.
 * Each finished entry remembers that it was registered, even when the device has
 * no usable route.
 *
 * A permanent error costs only the device it came from. These are the errors
 * that __DmStartupFromStatus turns into DmStartupFailed. The device gets one
 * error line, is not asked again and gets no DMA, and the call goes on with the
 * next device.
 * Any other error ends the call. The entries before it are kept, so the call can
 * be repeated or the group removed later.
 * @param group Finished publication group. Removal must not have started.
 * @return OS_EOK once every entry is handled, or the first error that a later
 *         attempt can fix.
 */
__EXTERN oserr_t
DmPublicationPrepareDma(
    _InOut_ struct DmPublicationGroup* group);

/**
 * @brief Enables eligible entries, remembering each success for later retries.
 *
 * @param group Finished group with DMA publication complete. Removal must not have started.
 * @return OS_EOK on success, OS_EBUSY for an unfinished or removing group, or the
 *         first binding error. An error leaves every description registered.
 */
__EXTERN oserr_t
DmPublicationEnableBinding(
    _InOut_ struct DmPublicationGroup* group);

/**
 * @brief Removes entries in reverse order, clearing IDs only after success.
 * Stop clients first. On failure, keep the group and its owner alive for retry.
 * While removal is incomplete, adding descriptions and enabling drivers are
 * forbidden. Successful removal leaves an empty Collecting group for reuse.
 *
 * @param group Group to remove, including an incomplete or already removed group.
 * @return OS_EOK when empty, or the first removal error.
 */
__EXTERN oserr_t
DmPublicationRemove(
    _InOut_ struct DmPublicationGroup* group);

#endif
