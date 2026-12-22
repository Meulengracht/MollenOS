/**
 * MollenOS
 *
 * Copyright (C) Philip Meulengracht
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

#ifndef __DEVICED_RP1_CHILD_H__
#define __DEVICED_RP1_CHILD_H__

#include <device-bus.h>
#include <os/types/device.h>

// Forward declarations
struct Rp1Child;

// The device operations of every RP1 child device. The context of a
// registration that uses them is the child's struct Rp1Child.
extern const DmDeviceBusOperations_t g_rp1ChildBusOperations;

/**
 * @brief Answer a request of a child's driver: its resources and its
 * firmware node description here, and every request
 * that reaches its dependencies through DmConsumerRequest
 * (dependency/consumer/consumer.h), with the rules of this bus.
 *
 * @param child Child kept alive by a resource reference. The caller marked
 *              the child busy and does not hold Bus->Lock.
 * @param principal Transport-verified driver process.
 * @param request Any request but the interrupt requests.
 * @param buffer Request/result storage.
 * @param length Size of the request buffer.
 * @return OS_EOK on success or the request error. Resources created before an
 *         error remain recorded in the child for retry or destruction.
 */
__EXTERN oserr_t
Rp1ChildResourceControl(
    _InOut_ struct Rp1Child*    child,
    _In_    uuid_t              principal,
    _In_    enum OSIOCtlRequest request,
    _InOut_ void*               buffer,
    _In_    size_t              length);

/**
 * @brief Set up the dependency record of a child when the bus collects it.
 * Every child gets the dependency plan of its own node decoded. Needs no
 * lock. The bus is still being created.
 *
 * @param child Child whose Bus and Firmware are set.
 * @return OS_EOK, or OS_EOOM when the plan could not be stored.
 */
__EXTERN oserr_t
Rp1ChildDependenciesCollect(
    _InOut_ struct Rp1Child* child);

/**
 * @brief Tell whether a child holds clocks or pin states that deviced set up.
 * The bus cannot be removed while one does.
 *
 * @param child Inventory entry. The caller holds the bus lock, and the child
 *              is idle (Rp1RuntimePrepareRemoval checks that first).
 * @return Nonzero while a child whose plan names an owned entry is
 *         prepared, or keeps tokens after a release that failed.
 */
__EXTERN int
Rp1ChildHoldsDependencies(
    _In_ const struct Rp1Child* child);

/**
 * @brief Tell whether a child works as a controller whose clocks, pin states
 * or GPIO lines other devices still hold. The bus cannot be removed while
 * one does, because those devices need the controller's driver until they
 * have stopped. An ended controller counts as well while its users have not
 * left. Takes the dependency lock itself.
 *
 * @param child Inventory entry. The caller holds the bus lock.
 * @return Nonzero while the child's controller has users.
 */
__EXTERN int
Rp1ChildControllerInUse(
    _In_ const struct Rp1Child* child);

/**
 * @brief Check preparation before adding a DMA or interrupt reference.
 * A child whose plan names a clock, pin state or other entry that an owner
 * serves must be prepared by the requesting process first, since those stay
 * in use until the reference is released. A child whose plan is empty, or
 * holds only fixed entries, passes.
 *
 * @param child Inventory entry. The caller holds the bus lock, and is either
 *              the child's own request or has found the child idle.
 * @param principal Verified process, or zero for a trusted internal query.
 * @return OS_EOK. OS_EBUSY while the bus shuts down or before DevicePrepare.
 *         OS_EPERMISSIONS when another process
 *         prepared the device.
 */
__EXTERN oserr_t
Rp1ChildRequirePrepared(
    _In_ const struct Rp1Child* child,
    _In_ uuid_t                 principal);

/**
 * @brief Release registered resources after all child users have stopped.
 * Refuses with OS_EBUSY, and logs an error, for a child whose request runs,
 * which a registry that removed the child never leaves behind. Call without
 * the bus lock and the dependency lock: releasing the dependencies of a
 * driver that never called DeviceStop goes through their owners, which may
 * send requests to drivers.
 *
 * @param child Unpublished child whose hardware has stopped.
 * @return Cleanup status. On failure, keep the remaining resources for retry.
 */
__EXTERN oserr_t
Rp1ChildResourcesDestroy(
    _InOut_ struct Rp1Child* child);

/**
 * @brief Release what the driver of a child prepared, because the process of
 * that driver has ended: the supply choices and the dependencies (clocks,
 * pin states and GPIO lines), whatever process prepared them. A child that
 * still holds DMA references or an interrupt source keeps its dependencies,
 * and that is logged. A failed release of a dependency is logged as well, and
 * keeps that token for a later cleanup. The registered resources stay.
 * Call with the child busy and without the bus lock and the dependency lock:
 * the releases may send requests to the rp1 driver. Takes the bus lock
 * itself for the check of the DMA and interrupt users.
 *
 * @param child The child whose driver ended.
 */
__EXTERN void
Rp1ChildPreparationEnd(
    _InOut_ struct Rp1Child* child);

#endif //!__DEVICED_RP1_CHILD_H__
