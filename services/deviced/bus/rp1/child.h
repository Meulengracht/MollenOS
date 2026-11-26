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
 * @brief Query a child's resources and Ethernet configuration, prepare it or reset its PHY.
 * 
 * @param child Child kept alive by a resource reference. The caller must hold Bus->Lock.
 * @param principal Transport-verified driver process.
 * @param request Resource or configuration query, device stage or PHY reset.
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
 * @brief Release registered resources after all child users have stopped.
 * 
 * @param child Unpublished child whose hardware has stopped.
 * @return Cleanup status. On failure, keep the remaining resources for retry.
 */
__EXTERN oserr_t
Rp1ChildResourcesDestroy(
    _InOut_ struct Rp1Child* child);

#endif //!__DEVICED_RP1_CHILD_H__
