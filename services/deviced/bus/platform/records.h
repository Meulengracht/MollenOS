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
 * published firmware node. Most files of the bus include this header. Each
 * part of the bus declares its functions in a header of its own, next to the
 * source that implements them, in one of four folders: lifecycle/ (the bus
 * itself), requests/ (requests from a driver about its own device), owners/
 * (dependency owners and regulators) and controller/ (devices that switch
 * GPIO lines or clocks for other devices).
 */

#ifndef __DEVICED_PLATFORM_RECORDS_H__
#define __DEVICED_PLATFORM_RECORDS_H__

#include <ddk/devices/platform.h>
#include <ddk/devices/resources.h>
#include <os/usched/mutex.h>
#include <stdatomic.h>

#include <bus/platform/platform.h>
#include <core/publication.h>
#include <firmware/bindings/dependencies.h>
#include <firmware/tree/tree.h>
#include <dma-types.h>

struct PlatformPreparation;
struct PlatformDependencyOwner;
struct PlatformController;
struct PlatformRegulator;

// SupplyManaged keeps one bit per dependency plan entry.
_Static_assert(FDT_PLATFORM_MAX_DEPENDENCIES <= 32, "SupplyManaged needs one bit per plan entry");

/**
 * @brief Whether an interrupt source has a lease, and whether the kernel has
 * confirmed its attachment.
 */
enum PlatformInterruptLeaseState {
    // No lease. Principal and Allocation are UUID_INVALID. A zeroed entry
    // starts here. A reservation leaves it. A release returns here.
    PlatformInterruptLeaseFree = 0,
    // Reserved, but the attachment is not confirmed yet: the attach failed and
    // closing the allocation failed too. The lease may refer to a busy group
    // whose process or kind has not been checked. A later final rejection can
    // release it, and a later successful attach confirms it.
    PlatformInterruptLeasePending,
    // The attachment is confirmed, and must stay intact until it is closed.
    PlatformInterruptLeaseAttached
};

/**
 * @brief Interrupt allocation and the process responsible for it.
 * The lease keeps device dependencies in use until the kernel attachment closes.
 * Allocation is UUID_INVALID exactly in PlatformInterruptLeaseFree.
 */
struct PlatformInterruptLease {
    uuid_t                           Principal;
    uuid_t                           Allocation;
    enum PlatformInterruptLeaseState State;
};

/**
 * @brief Tell whether an interrupt source has a lease, pending or attached.
 *
 * @param lease The lease to check.
 * @return Non-zero unless the lease is PlatformInterruptLeaseFree.
 */
static inline int
PlatformInterruptLeaseInUse(
    _In_ const struct PlatformInterruptLease* lease)
{
    return lease->State != PlatformInterruptLeaseFree;
}

/**
 * @brief Whether a device may be given to a driver.
 */
enum PlatformBinding {
    // Nothing holds the device back. Bus nodes are never bound and stay here.
    PlatformBindingAllowed,
    // The device is published, but held back from its driver because a
    // dependency has no owner yet. See lifecycle/waiting.c.
    PlatformBindingWaiting
};

/**
 * @brief Published firmware node and its runtime state.
 * Resources stores memory-mapped I/O handles. Preparation stores dependency tokens.
 * Stop can release dependencies only after IRQ and DMA references are released.
 * Controller is set while the device works as a GPIO or clock controller for
 * other devices. Binding says whether the device is held back from its driver.
 * SupplyManaged has a bit set for each supply plan entry that the driver runs
 * itself (DeviceSupplyManage), and SupplyPrincipal is that driver. A prepare
 * by another process clears the bits. Removal of the device clears them too.
 * Plan holds the PlanCount entries of the device's dependency plan, decoded
 * once when the bus collected the device (lifecycle/plan.c). PlanStatus is
 * the result of that decode, and Plan is valid only when it is OS_EOK. These
 * three do not change after collection, so they can be read without the lock.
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
    enum PlatformBinding          Binding;
    uint32_t                      SupplyManaged;
    uuid_t                        SupplyPrincipal;
    struct FdtPlatformDependency* Plan;
    uint32_t                      PlanCount;
    oserr_t                       PlanStatus;
};

/**
 * @brief Whether a platform bus still takes requests.
 */
enum PlatformBusState {
    // Devices can be published, prepared and used.
    PlatformBusActive,
    // PlatformBusDestroy has started. New references and requests are
    // refused, because the device records may be freed.
    PlatformBusRemoving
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
    enum PlatformBusState           State;
    struct PlatformDependencyOwner* Owners;
    struct PlatformRegulator*       Regulators;
};

#endif //!__DEVICED_PLATFORM_RECORDS_H__
