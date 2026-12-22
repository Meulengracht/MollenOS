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
 * The records of the RP1 bus: the bus of one RP1 PCI function and its child
 * devices. The hardware constants of the chip are in bus/rp1/registers.h.
 * For the files in bus/rp1 only. Code outside this directory includes
 * bus/rp1/rp1.h.
 */

#ifndef __DEVICED_RP1_BUS_H__
#define __DEVICED_RP1_BUS_H__

#include <ddk/devices/resources.h>
#include <os/usched/cond.h>
#include <os/usched/mutex.h>
#include <stdatomic.h>

#include <dependency/consumer/consumer.h>
#include <firmware/boards/rp1.h>
#include <bus/pci/bars.h>

// Forward declarations
struct PciDevice;
struct DmPublicationGroup;
struct Rp1Runtime;

/**
 * @brief Registered memory resources and DMA users of one RP1 child.
 * Published stores resources already created, including partial setup after an
 * error. Before Ethernet shutdown, all DMA leases counted by DmaReferences must
 * be released.
 */
struct Rp1ChildResources {
    struct DeviceResources Published;
    uint32_t               DmaReferences;
};

/**
 * @brief Whether a published child may be given to its driver. See
 * waiting.c. Protected by Rp1Bus.Lock.
 */
enum Rp1ChildBinding {
    // The driver may be bound. A zeroed child starts here.
    Rp1ChildBindingAllowed = 0,
    // A dependency of the child's plan has no owner yet, so the child is
    // published without a driver. Rp1WaitingRelease moves it back to
    // Rp1ChildBindingAllowed once nothing is missing
    // (DmConsumerWaitingCheck).
    Rp1ChildBindingWaiting
};

/**
 * @brief One hardware block inside RP1 and its device-manager state.
 * Firmware contains names and other data that point into the device tree.
 * The child stays with Bus until bus destruction. Each resource reference keeps
 * the bus and its PCI parent alive, and the parent keeps firmware mapped.
 * Before accessing a child without a resource reference, the caller must ensure
 * that the bus and host stay alive for the duration of the access.
 *
 * Consumer holds the dependencies of the child and whether its driver has
 * prepared it (dependency/consumer/consumer.h). Every child has the plan of
 * its own node. A child whose plan is empty keeps what the firmware set up,
 * and its preparation holds no token. Consumer.Controller is set while the
 * child works as a controller for other devices. The clock block and the
 * GPIO block do, once the rp1 driver enables them. Binding tells
 * whether the child waits for an owner before its driver may be bound.
 *
 * A request of the child's driver marks the child busy and changes Consumer
 * and Resources.Published without the bus lock (see the locking rule in
 * dependency/consumer/consumer.h). Binding, Resources.DmaReferences and the
 * busy state itself are protected by the bus lock.
 */
struct Rp1Child {
    struct Rp1Child*            Next;
    struct Rp1Bus*              Bus;
    uuid_t                      DeviceId;
    struct FdtRp1Device         Firmware;
    struct Rp1ChildResources    Resources;
    struct DmDependencyConsumer Consumer;
    enum Rp1ChildBinding        Binding;
};

/**
 * @brief Hardware blocks inside one RP1 PCI device and their saved IDs.
 * Creation reads the firmware descriptions. Device-manager registration, interrupt
 * setup and DMA setup happen separately. PCI address ranges are copied here.
 * Host and firmware strings point to existing data, which the PCI host must keep
 * available and mapped until this object is destroyed.
 */
/**
 * @brief How far the shared RP1 runtime (interrupt routing and PCI messages)
 * has come. Runtime is NULL in Rp1BusStopped and set in every other state.
 * Protected by Rp1Bus.Lock.
 */
enum Rp1BusState {
    // No runtime exists. A zeroed bus starts here. Rp1RuntimeStart leaves it.
    // Rp1RuntimeStop returns here once the runtime is freed.
    Rp1BusStopped = 0,
    // Rp1RuntimeStart has allocated the runtime and is setting it up. A start
    // whose rollback could not finish stays here too. Requests are refused.
    // A successful start moves to Rp1BusRunning.
    Rp1BusStarting,
    // Setup is complete and children may use the bus. Rp1RuntimePrepareRemoval
    // moves to Rp1BusRemoving.
    Rp1BusRunning,
    // Removal is prepared: no child holds an interrupt source. New
    // reservations, DMA grants and preparation are refused. Interrupt queries,
    // resource requests and DeviceStop still pass, so drivers can release
    // their setup. Rp1RuntimeStop moves to Rp1BusStopping.
    Rp1BusRemoving,
    // Rp1RuntimeStop is tearing the runtime down, or a removal was prepared on
    // a runtime that never finished setup. Every request is refused. A stop
    // that frees the runtime moves to Rp1BusStopped.
    Rp1BusStopping
};

struct Rp1Bus {
    // Protects State, Runtime with its sources, and every child's Binding,
    // Resources.DmaReferences and busy state (Consumer.RequestState). It is
    // held for short sections only, with no request to a driver and no
    // sleep inside. When both are needed, take the PCI lock before this
    // lock. A child request marks its child busy under this lock and then
    // runs without it, taking it again only for short sections: the
    // interrupt requests, which use the shared runtime, and the stage
    // checks. The requests that DmConsumerRequest handles take the
    // dependency lock for short sections only, never while this lock is
    // held, and send their requests to controller drivers with neither lock
    // held (dependency/owners.h). No request enters PCI locking paths. PCI
    // access may take the host's configuration lock last during setup or
    // cleanup.
    struct usched_mtx Lock;

    // Signalled when a child stops being busy. A request for a busy child
    // waits on it with Lock.
    struct usched_cnd Idle;

    // Description supplied by the PCI host. Do not free it when releasing the bus.
    const struct FdtPciHost* Host;
    // Set by PCI attachment. Child resource callbacks take their own parent references.
    struct PciDevice*        Parent;
    // Each child resource reference also keeps Parent alive. Atomic because registry
    // callbacks for different children may run concurrently.
    atomic_uint              HostBusReferences;

    struct Rp1Child* Children;
    unsigned int     ChildCount;

    // Copies of the six PCI address ranges used to check that each child's
    // registers fit within memory assigned to RP1.
    struct PciBar      Bars[PCI_BAR_COUNT];
    // Stores messages and mappings, including partial setup or cleanup.
    struct Rp1Runtime* Runtime;
    enum Rp1BusState   State;

    // The SYSINFO CHIP_ID of this RP1, read when the runtime starts (see
    // RP1_CHIP_ID_C0). 0 until then. Children are prepared only on C0.
    uint32_t           ChipId;

    // Registered when the bus is created, so a controller enabled on another
    // bus releases the waiting children of this one (waiting.c).
    struct DmWaitingBusListener WaitingListener;
};

/**
 * @brief Tell whether the bus takes new work from its children: DMA grants,
 * interrupt reservations and Ethernet preparation. Hold bus->Lock.
 *
 * @param bus The RP1 bus.
 * @return Non-zero in Rp1BusRunning only.
 */
static inline int
Rp1BusAcceptsRequests(
    _In_ const struct Rp1Bus* bus)
{
    return bus->State == Rp1BusRunning;
}

/**
 * @brief Tell whether the runtime has finished setup and its stop has not
 * started. This is wider than Rp1BusAcceptsRequests: it stays true while
 * removal is prepared, so interrupt queries, resource requests and DeviceStop
 * keep working until the runtime is stopped. Hold bus->Lock, or be the
 * request of a busy child: the state does not change while a child is busy.
 *
 * @param bus The RP1 bus.
 * @return Non-zero in Rp1BusRunning and Rp1BusRemoving.
 */
static inline int
Rp1BusIsSetUp(
    _In_ const struct Rp1Bus* bus)
{
    return bus->State == Rp1BusRunning || bus->State == Rp1BusRemoving;
}

/**
 * @brief Tell whether removal of the runtime has begun. Hold bus->Lock, or be
 * the request of a busy child: the state does not change while a child is
 * busy.
 *
 * @param bus The RP1 bus.
 * @return Non-zero in Rp1BusRemoving and Rp1BusStopping.
 */
static inline int
Rp1BusIsShuttingDown(
    _In_ const struct Rp1Bus* bus)
{
    return bus->State == Rp1BusRemoving || bus->State == Rp1BusStopping;
}

/**
 * @brief Adds device-manager entries for RP1's firmware-described hardware blocks.
 * Each entry is placed below the RP1 PCI device. PCI prepares DMA and interrupts
 * separately after all entries are added, then enables driver binding. A child
 * that waits for an owner of its plan is left out of that, and waits until
 * Rp1WaitingRelease hands it to its driver (waiting.c).
 * If preparation fails, the descriptions stay registered for retry.
 * If adding an entry fails, the group keeps the entries already added so PCI
 * can remove them. Each saved child ID is cleared after successful removal.
 *
 * @param bus List of RP1 hardware blocks to add.
 * @param endpoint RP1 PCI device, already registered with the device manager.
 *                 Must be the parent recorded when this bus was attached.
 * @param group Tracks added entries so drivers can be found or entries removed
 *              together, and saves where each child's device ID is stored.
 * @return OS_EOK if every child is added, or the first registration error.
 */
__EXTERN oserr_t
Rp1BusPublish(
    _InOut_ struct Rp1Bus*             bus,
    _In_    const struct PciDevice*    endpoint,
    _InOut_ struct DmPublicationGroup* group);

/**
 * @brief Builds a list of RP1 hardware blocks from firmware descriptions.
 * Checks each block's addresses against the PCI memory ranges. Device-manager
 * registration, DMA and interrupt setup happen separately. The host description
 * and its firmware data must stay available until Rp1BusDestroy frees the list.
 *
 * @param host Firmware description for the PCI host containing RP1.
 * @param bars Six address ranges reported for the RP1 PCI device. BAR1 must be
 *             assigned and large enough to contain RP1's control registers.
 * @param busOut Receives the new list on success. Set to NULL on failure after
 *               the initial check that host, bars, and busOut are non-NULL.
 * @return OS_EOK on success, or an error for invalid inputs, unusable PCI ranges
 *         or firmware data, or failed memory allocation. Any partly built list
 *         is freed on error.
 */
__EXTERN oserr_t
Rp1BusCreate(
    _In_  const struct FdtPciHost* host,
    _In_  const struct PciBar*     bars,
    _Out_ struct Rp1Bus**          busOut);

/**
 * @brief Free the list after all device-manager entries have been removed.
 * Published IDs and resource references must be cleared first. The group needs
 * the stored IDs while removing entries, even after the registry releases its
 * resource reference. Release callbacks leave the list allocated.
 * Every child that works as a controller has its controller ended before
 * any child releases its dependencies, and the list is kept while a device
 * of another bus still holds a clock, a pin state or a GPIO line of such a
 * controller.
 *
 * @param bus List to release. NULL is allowed.
 *            The caller must prevent publication, registry entry removal and
 *            new resource references during this call. Hold the PCI lock if a
 *            runtime exists. This function takes bus->Lock and the
 *            dependency lock.
 * @return OS_EOK after freeing the list (or for NULL), OS_EBUSY while IDs,
 *         resource references or users of a controller remain. The caller
 *         must keep the parent alive and retry before continuing cleanup.
 */
__EXTERN oserr_t
Rp1BusDestroy(
    _In_ struct Rp1Bus* bus);

#endif //!__DEVICED_RP1_BUS_H__
