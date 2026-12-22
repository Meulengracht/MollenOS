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
 */

#ifndef __DEVICED_RP1_RUNTIME_H__
#define __DEVICED_RP1_RUNTIME_H__

#include <bus/rp1/bus.h>
#include <ddk/types/interrupt-source.h>

/**
 * @brief Prepare shared hardware after descriptions are registered and the host
 * message domain is resolved, before PCI enables driver binding. Repeated calls
 * reuse a ready runtime while it accepts requests from child devices.
 *
 * @param bus Attached bus, with the PCI lock and bus->Lock held in that order.
 *            The bus owns any resources left after failed setup or cleanup.
 * @return OS_EOK when child interrupts and DMA descriptions are usable.
 */
__EXTERN oserr_t
Rp1RuntimeStart(
    _InOut_ struct Rp1Bus* bus);

/**
 * @brief Stop and free runtime resources after child devices and their interrupt
 * interfaces are removed.
 * Hold the PCI lock, then bus->Lock. Failure keeps all resources still in use.
 * A bus with no runtime needs only bus->Lock during creation rollback.
 *
 * @param bus Bus that owns the runtime resources.
 * @return OS_EOK, OS_EBUSY for subscriptions or a running request (see
 *         Rp1RuntimePrepareRemoval), or a retryable cleanup error.
 */
__EXTERN oserr_t
Rp1RuntimeStop(
    _InOut_ struct Rp1Bus* bus);

/**
 * @brief Block new subscriptions before removing the publication group. Existing
 * subscriptions must be released before this call can block new requests.
 * A child that works as a controller whose clocks other devices still hold
 * keeps the bus as well. Takes the dependency lock for that check. A child
 * whose request runs keeps the bus too, because the state of the bus must
 * not change under a running request (dependency/consumer/consumer.h).
 *
 * @param bus Attached bus, with the PCI lock and bus->Lock held in that order.
 * @return OS_EBUSY while a child has a request running, still owns a
 *         subscription, holds clocks, pin states or DMA references, or works
 *         as a controller that is in use. Otherwise OS_EOK.
 */
__EXTERN oserr_t
Rp1RuntimePrepareRemoval(
    _InOut_ struct Rp1Bus* bus);

/**
 * @brief Tell whether a child still holds an interrupt source of the runtime.
 * Hold child->Bus->Lock.
 *
 * @param child The child to look for.
 * @return Non-zero while a source names the child as its owner. Zero when no
 *         runtime exists.
 */
__EXTERN int
Rp1RuntimeChildHoldsSource(
    _In_ const struct Rp1Child* child);

/**
 * @brief Execute a child's interrupt request with its bus lock held.
 *
 * @param child Child context that must stay valid for this request, with
 *              child->Bus->Lock held.
 * @param principal Kernel-authenticated caller identity, never a reply endpoint.
 * @param request Validated fixed-size request buffer.
 * @return Operation status. Incomplete cleanup leaves resource ownership unchanged.
 */
__EXTERN oserr_t
Rp1RuntimeControl(
    _InOut_ struct Rp1Child*                     child,
    _In_    uuid_t                               principal,
    _InOut_ struct DeviceInterruptSourceRequest* request);

/**
 * @brief Release every interrupt source of a child whose driver process has
 * ended. Each source is released as its driver would release it, with the
 * allocation and process saved in the source (Rp1RuntimeControl): delivery
 * stops in the RP1, then the kernel attachment is closed. The kernel has
 * already removed the interrupt groups of the ended process, and its answer
 * that the group is gone (OS_ENOENT) counts as released. A source whose
 * release fails stays with the child, is logged, and the next source is
 * released anyway. Nothing happens without a runtime. Hold child->Bus->Lock.
 *
 * @param child The child whose driver ended.
 */
__EXTERN void
Rp1RuntimeReleaseChildSources(
    _InOut_ struct Rp1Child* child);

#endif
