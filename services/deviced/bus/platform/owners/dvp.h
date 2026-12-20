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
 * Owners of the reset lines and clock gates of the HDMI "dvp" blocks
 * ("brcm,brcm2711-dvp") of the BCM2711 and BCM2712. See dvp.c.
 */

#ifndef __DEVICED_PLATFORM_OWNERS_DVP_H__
#define __DEVICED_PLATFORM_OWNERS_DVP_H__

#include <bus/platform/records.h>

/**
 * @brief Register an owner for every enabled "brcm,brcm2711-dvp" node of the
 * bus's tree. The owner handles resets 0 to 5 and clocks 0 and 1 of its
 * node. The clocks are handled only when the node's parent clock is a fixed
 * clock. A node whose register range does not decode is logged and gets no
 * owner. Registration reads the tree only. The registers are mapped the first
 * time a device acquires a reset or a clock of the node. Takes Bus->Lock and
 * the dependency lock itself, once for each registration.
 *
 * @param bus Bus that is being created.
 * @return OS_EOK, or OS_EOOM when an owner could not be allocated. The
 *         owners registered so far stay on the bus, for PlatformBusDestroy.
 */
__EXTERN oserr_t
PlatformDvpBlocksRegister(
    _In_ struct PlatformBus* bus);

/**
 * @brief Unmap the registers of every dvp owner of the bus, then unregister
 * and free the owner. Needs the dependency lock as well as Bus->Lock.
 *
 * @param bus Bus that is being destroyed.
 * @return OS_EOK, OS_EBUSY while a device still holds a reset or a clock of
 *         any dvp owner (nothing is removed in that case), or the error of a
 *         register unmap. An owner whose registers could not be unmapped
 *         stays registered, so the call can be repeated.
 */
__EXTERN oserr_t
PlatformDvpBlocksRemove(
    _In_ struct PlatformBus* bus);

#endif //!__DEVICED_PLATFORM_OWNERS_DVP_H__
