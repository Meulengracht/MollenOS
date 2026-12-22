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
 * source that implements them, in one of three folders: lifecycle/ (the bus
 * itself), requests/ (requests from a driver about its own device) and
 * owners/ (the pin state owners). The dependencies of a device
 * and the devices that work as controllers for others are handled by the
 * dependency layer in services/deviced/dependency, for every bus.
 */

#ifndef __DEVICED_PLATFORM_RECORDS_H__
#define __DEVICED_PLATFORM_RECORDS_H__

#include <ddk/devices/platform.h>
#include <ddk/devices/resources.h>
#include <os/usched/cond.h>
#include <os/usched/mutex.h>
#include <stdatomic.h>

#include <bus/platform/platform.h>
#include <core/interrupt-leases.h>
#include <core/publication.h>
#include <dependency/consumer/consumer.h>
#include <dependency/owners/regulator.h>
#include <firmware/bindings/dependencies.h>
#include <firmware/tree/tree.h>
#include <dma-types.h>

struct PlatformPinController;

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
 * by the file that writes them. The two groups that do not change after
 * collection need no lock. The request of the device changes Consumer,
 * Resources and Interrupts while it holds the device busy, without Bus->Lock.
 * Binding and DmaReferences are changed under Bus->Lock. See the locking
 * rule below.
 */
struct PlatformEntry {
    // lifecycle/collect.c, when the bus collects the device. They do not
    // change afterwards.
    struct PlatformEntry*         Next;
    struct PlatformBus*           Bus;
    PlatformDevice_t              Firmware;
    uint32_t                      ParentNode;
    int                           IsBus;

    // The dependencies of the device: its plan, the tokens it holds, its
    // supply choices and its controller record. lifecycle/collect.c sets
    // Tree, Node and Name, and the dependency layer writes the rest, see
    // dependency/consumer/consumer.h.
    struct DmDependencyConsumer   Consumer;

    // lifecycle/bus.c at publication, and lifecycle/waiting.c when a waiting
    // device is released. Binding says whether the device is held back from
    // its driver.
    uuid_t                        DeviceId;
    enum PlatformBinding          Binding;

    // requests/device.c: the memory-mapped I/O handles of the device.
    struct DeviceResources        Resources;

    // requests/dma.c: grants from PlatformPrepareDma not released yet.
    uint32_t                      DmaReferences;

    // requests/interrupts.c: one lease per interrupt source, kept by the
    // shared lease code (core/interrupt-leases.h). Stop can release the
    // dependency tokens only after these leases and the DMA references above
    // are released.
    struct DmInterruptLease       Interrupts[PLATFORM_DEVICE_MAX_INTERRUPTS];
};

/**
 * @brief Whether a platform bus still takes requests.
 */
enum PlatformBusState {
    // Devices can be published, prepared and used.
    PlatformBusActive,
    // PlatformBusDestroy has started. New references and requests are
    // refused, because the device records may be freed. Destroy moves here
    // only while no request of a device runs.
    PlatformBusRemoving
};

/**
 * Locking rule of the platform bus. A request of a device's driver marks the
 * device busy and runs without Bus->Lock, as the locking rule in
 * dependency/consumer/consumer.h describes. The functions in requests/ that
 * handle a request say "Call with the device busy". Every other function
 * declared in bus/platform expects Bus->Lock to be held, unless its
 * documentation says "Takes Bus->Lock itself." (then the caller must not
 * hold it) or "Needs no lock." The suffix Locked marks only the form that
 * expects the lock, where a function also exists in a form that takes the
 * lock itself.
 *
 * Bus->Lock protects State, the device list, every device's Binding and
 * DmaReferences, and the busy state of every device (Consumer.RequestState).
 * It is held for short sections only, with no request to a driver and no
 * sleep inside. Idle is the condition that a request waits on while another
 * request of its device runs.
 *
 * Lock order, as the code takes the locks:
 * 1. The DMA lock (core/dma.c) is taken before Bus->Lock. A device request
 *    holds it only when it turns DMA on (the DeviceStart stage), and then
 *    also while it waits for its device to be idle.
 * 2. The driver list lock (core/drivers.c) is never taken while Bus->Lock is
 *    held.
 * 3. The dependency lock (dependency/owners.h) is taken after Bus->Lock, and
 *    Bus->Lock is never taken while the dependency lock is held. The
 *    functions of this bus that say "Needs the dependency lock as well as
 *    Bus->Lock." expect both.
 * 4. Requests to a controller driver (dependency/controller/calls.h) and
 *    waits are made with neither Bus->Lock nor the dependency lock held,
 *    only the operation lock of that controller or of a regulator list. Of
 *    the requests of this bus, only those of the device whose request makes
 *    the call, and those that use the same controller or regulator list,
 *    wait for it. Other devices of the bus are served. The release of a
 *    device that leaves the registry (__PlatformRelease), and the cleanup
 *    after its driver's process ended (__PlatformDriverLost), mark the
 *    device busy in the same way as a request, so they too run without
 *    Bus->Lock.
 */

/**
 * @brief Platform device records, publication group and firmware tree.
 * Lock protects runtime state, and Idle wakes the requests that wait for a
 * busy device (see the locking rule above). References counts active device
 * users. Before destruction, these users must release their references and
 * resources. Regulators lists the supply owners
 * registered for the tree's regulator nodes when the bus was created.
 * PinControllers lists the pin state owners registered at the same time for
 * pin controllers without a driver (owners/pins.c).
 */
struct PlatformBus {
    struct FdtTree*               Tree;
    struct PlatformEntry*         Entries;
    struct DmPublicationGroup     Publication;
    uuid_t                        DeviceId;
    atomic_uint                   References;
    struct usched_mtx             Lock;
    struct usched_cnd             Idle;
    enum PlatformBusState         State;
    struct DmRegulatorList        Regulators;
    struct PlatformPinController* PinControllers;
    struct DmWaitingBusListener   WaitingListener;
};

#endif //!__DEVICED_PLATFORM_RECORDS_H__
