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
 * Supply owners for the regulator nodes of the firmware tree. See regulator.c.
 */

#ifndef __DEVICED_PLATFORM_OWNERS_REGULATOR_H__
#define __DEVICED_PLATFORM_OWNERS_REGULATOR_H__

#include <bus/platform/records.h>

/**
 * @brief Register a supply owner for every supported "regulator-fixed" and
 * "regulator-gpio" node of the bus's tree. An unsupported regulator is
 * logged and gets no owner. Takes Bus->Lock and the dependency lock itself,
 * once for each registration.
 *
 * @param bus Bus that is being created.
 * @return OS_EOK, or OS_EOOM when an owner could not be allocated. The
 *         owners registered so far stay on the bus, for PlatformBusDestroy.
 */
__EXTERN oserr_t
PlatformRegulatorsRegister(
    _In_ struct PlatformBus* bus);

/**
 * @brief Unregister and free every regulator owner of the bus.
 * Needs the dependency lock as well as Bus->Lock.
 *
 * @param bus Bus that is being destroyed.
 * @return OS_EOK, or OS_EBUSY while a device still holds a regulator. Nothing
 *         is removed in that case.
 */
__EXTERN oserr_t
PlatformRegulatorsRemove(
    _In_ struct PlatformBus* bus);

#endif //!__DEVICED_PLATFORM_OWNERS_REGULATOR_H__
