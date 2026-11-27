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
struct PlatformPinController;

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
 * @brief Published firmware node and its runtime state. The fields are grouped
 * by the file that writes them. Hold Bus->Lock when accessing them, except for
 * the two groups that do not change after collection.
 */
struct PlatformEntry {
    // lifecycle/collect.c, when the bus collects the device. They do not
    // change afterwards.
    struct PlatformEntry*         Next;
    struct PlatformBus*           Bus;
    PlatformDevice_t              Firmware;
    uint32_t                      ParentNode;
    int                           IsBus;

    // lifecycle/plan.c, once when the bus collects the device. Plan holds the
    // PlanCount entries of the device's dependency plan. PlanStatus is the
    // result of the decode, and Plan is valid only when it is OS_EOK. These do
    // not change after collection, so they can be read without the lock.
    struct FdtPlatformDependency* Plan;
    uint32_t                      PlanCount;
    oserr_t                       PlanStatus;

    // lifecycle/bus.c at publication, and lifecycle/waiting.c when a waiting
    // device is released. Binding says whether the device is held back from
    // its driver.
    uuid_t                        DeviceId;
    enum PlatformBinding          Binding;

    // requests/device.c: the memory-mapped I/O handles of the device.
    struct DeviceResources        Resources;

    // requests/prepare.c: the dependency tokens. Stop can release them only
    // after interrupt leases and DMA references are released.
    struct PlatformPreparation*   Preparation;

    // requests/dma.c: grants from PlatformPrepareDma not released yet.
    uint32_t                      DmaReferences;

    // requests/interrupts.c: one lease per interrupt source.
    struct PlatformInterruptLease Interrupts[PLATFORM_DEVICE_MAX_INTERRUPTS];

    // controller/controller.c: set while the device works as a GPIO or clock
    // controller for other devices.
    struct PlatformController*    Controller;

    // requests/supply.c: SupplyManaged has a bit set for each supply plan
    // entry that the driver runs itself (DeviceSupplyManage), and
    // SupplyPrincipal is that driver. A prepare by another process clears the
    // bits. Removal of the device clears them too.
    uint32_t                      SupplyManaged;
    uuid_t                        SupplyPrincipal;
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
 * Locking rule of the platform bus. Every function declared in
 * bus/platform expects Bus->Lock to be held, unless its documentation says
 * "Takes Bus->Lock itself." (then the caller must not hold it) or "Needs no
 * lock." The suffix Locked marks only the form that expects the lock, where
 * a function also exists in a form that takes the lock itself.
 *
 * Lock order, as the code takes the locks:
 * 1. The DMA lock (core/dma.c) is taken before Bus->Lock.
 * 2. The driver list lock (core/drivers.c) is never taken while Bus->Lock is
 *    held.
 * 3. Requests to a controller driver (controller/calls.h) are made with
 *    Bus->Lock held, often under the DMA lock too, so every request has a
 *    deadline and a controller driver must never call deviced while it
 *    handles one. See docs/device-controllers.md.
 */

/**
 * @brief Platform device records, publication group and firmware tree.
 * Lock protects runtime state and the registered dependency owners in Owners.
 * References counts active device users. Before destruction, these users must
 * release their references and resources. Regulators lists the supply owners
 * registered for the tree's regulator nodes when the bus was created.
 * PinControllers lists the pin state owners registered at the same time for
 * pin controllers without a driver (owners/pins.c).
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
    struct PlatformPinController*   PinControllers;
};

#endif //!__DEVICED_PLATFORM_RECORDS_H__
