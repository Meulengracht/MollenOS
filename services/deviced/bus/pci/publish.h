/**
 * MollenOS
 *
 * Copyright 2015, Philip Meulengracht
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
 */

#ifndef __DEVICED_BUS_PCI_PUBLISH_H__
#define __DEVICED_BUS_PCI_PUBLISH_H__

#include <core/publication.h>
#include <startup.h>

struct PciDevice;

/**
 * @brief Whether a removal or rollback of a PCI publication has to be finished
 * before the host can be published again. This is separate from the group
 * state: the removal also covers attachment removal preparation and the
 * published I/O handles, so it can be pending while the group is empty, or
 * before the group has begun its removal.
 */
enum PciPublicationCleanup {
    // Nothing is left to undo. A zeroed publication starts here. A removal or
    // a rollback of a failed staging leaves it.
    PciPublicationClean = 0,
    // A removal or rollback started and has not finished. The next publish
    // attempt finishes it first. A completed PciUnpublishDevice returns to
    // PciPublicationClean.
    PciPublicationCleanupPending
};

/**
 * @brief Tracks publication of one PCI host and its attached child buses.
 * Start with a zeroed structure. Group tracks registry entries and pending
 * driver binding. Cleanup records an unfinished removal or rollback.
 * PCI publication owns this structure and changes registry state through the
 * group API.
 */
struct PciPublication {
    struct DmPublicationGroup  Group;
    enum PciPublicationCleanup Cleanup;
};

/**
 * @brief Registers the host root and all PCI and attached child descriptions,
 * then prepares shared hardware before allowing drivers to bind.
 *
 * Complete the host's startup scan successfully before calling. Serialize calls
 * with other publication and host removal operations. Temporary function
 * attachment failures are retried before descriptions are added.
 *
 * If adding an entry fails, the partial group is removed. Repeated calls finish
 * pending rollback before adding descriptions again. Hardware preparation
 * failures keep all descriptions registered and defer binding. A later call
 * retries preparation and binding without restarting successful bindings.
 *
 * @param pciDevice Host root to publish. Child devices are added by this call.
 * @param result Caller-provided storage. Complete on success, retry for unfinished
 *               resources or temporary failure, or failed when the current
 *               description cannot be published or prepared.
 */
__EXTERN void
PciPublishDevice(
    _In_  struct PciDevice*       pciDevice,
    _Out_ struct DmStartupResult* result);

/**
 * @brief Removes the host's device-manager entries, children first, then destroys
 * published I/O resources.
 *
 * Stop the host's clients and release its PCI interrupt reservations before
 * calling. Active reservations return OS_EBUSY without removing any entries.
 * If removal or I/O destruction fails, keep the host and remaining resources
 * valid for retry. Complete cleanup before republishing.
 *
 * @param device The host root to unpublish.
 * @return OS_EOK when entries and I/O resources are removed, or a cleanup error.
 */
__EXTERN oserr_t
PciUnpublishDevice(
    _In_ struct PciDevice* device);

#endif // __DEVICED_BUS_PCI_PUBLISH_H__
