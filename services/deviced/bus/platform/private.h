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
 * The records of the platform bus: one PlatformBus and one PlatformEntry per
 * published firmware node. Each part of the bus declares its functions in a
 * header of its own, next to the source that implements them.
 */

#ifndef __DEVICED_PLATFORM_PRIVATE_H__
#define __DEVICED_PLATFORM_PRIVATE_H__

#include <ddk/devices/platform.h>
#include <ddk/devices/resources.h>
#include <os/usched/mutex.h>
#include <stdatomic.h>

#include <bus/platform/platform.h>
#include <core/publication.h>
#include <firmware/dependencies.h>
#include <firmware/tree.h>
#include <dma-types.h>

struct PlatformPreparation;
struct PlatformDependencyOwner;
struct PlatformController;
struct PlatformRegulator;

// SupplyManaged keeps one bit per dependency plan entry.
_Static_assert(FDT_PLATFORM_MAX_DEPENDENCIES <= 32, "SupplyManaged needs one bit per plan entry");

/**
 * @brief Interrupt allocation and the process responsible for it.
 * The lease keeps device dependencies in use until the kernel attachment closes.
 * Attached is set once attachment is confirmed. An unconfirmed lease may refer
 * to a busy group whose process or kind has not yet been checked. A later final
 * rejection can release that pending lease. Confirmed attachments must stay intact.
 */
struct PlatformInterruptLease {
    uuid_t Principal;
    uuid_t Allocation;
    int    Attached;
};

/**
 * @brief Published firmware node and its runtime state.
 * Resources stores memory-mapped I/O handles. Preparation stores dependency tokens.
 * Stop can release dependencies only after IRQ and DMA references are released.
 * Controller is set while the device works as a GPIO or clock controller for
 * other devices. Waiting is set while the device is held back from its driver
 * because a dependency has no owner yet.
 * SupplyManaged has a bit set for each supply plan entry that the driver runs
 * itself (DeviceSupplyManage), and SupplyPrincipal is that driver. A prepare
 * by another process clears the bits. Removal of the device clears them too.
 * Plan holds the PlanCount entries of the device's dependency plan, decoded
 * once when the bus collected the device (plan.c). PlanStatus is the result
 * of that decode, and Plan is valid only when it is OS_EOK. These three do not
 * change after collection, so they can be read without the lock.
 * Hold Bus->Lock when accessing the other fields.
 */
struct PlatformEntry {
    struct PlatformEntry*         Next;
    struct PlatformBus*           Bus;
    PlatformDevice_t              Firmware;
    uint32_t                      ParentNode;
    int                           IsBus;
    uuid_t                        DeviceId;
    struct DeviceResources        Resources;
    struct PlatformPreparation*   Preparation;
    uint32_t                      DmaReferences;
    struct PlatformInterruptLease Interrupts[PLATFORM_DEVICE_MAX_INTERRUPTS];
    struct PlatformController*    Controller;
    int                           Waiting;
    uint32_t                      SupplyManaged;
    uuid_t                        SupplyPrincipal;
    struct FdtPlatformDependency* Plan;
    uint32_t                      PlanCount;
    oserr_t                       PlanStatus;
};

/**
 * @brief Platform device records, publication group and firmware tree.
 * Lock protects runtime state and the registered dependency owners in Owners.
 * References counts active device users. Before destruction, these users must
 * release their references and resources. Regulators lists the supply owners
 * registered for the tree's regulator nodes when the bus was created.
 */
struct PlatformBus {
    struct FdtTree*                 Tree;
    struct PlatformEntry*           Entries;
    struct DmPublicationGroup       Publication;
    uuid_t                          DeviceId;
    atomic_uint                     References;
    struct usched_mtx               Lock;
    int                             Removing;
    struct PlatformDependencyOwner* Owners;
    struct PlatformRegulator*       Regulators;
};

#endif //!__DEVICED_PLATFORM_PRIVATE_H__
