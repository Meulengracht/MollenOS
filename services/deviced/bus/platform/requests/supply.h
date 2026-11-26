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
 * Supply requests from the driver of a platform device. See supply.c.
 */

#ifndef __DEVICED_PLATFORM_REQUESTS_SUPPLY_H__
#define __DEVICED_PLATFORM_REQUESTS_SUPPLY_H__

#include <bus/platform/records.h>

/**
 * @brief Handle OSIOCTLREQUEST_SUPPLY_CONTROL.
 *
 * @param entry Device whose supply is named.
 * @param principal Verified process identity, already checked as the device's driver.
 * @param buffer DeviceSupplyRequest. The answer is written back into it.
 * @param length Exact wire size.
 * @return See the functions in ddk/devices/supply.h.
 */
__EXTERN oserr_t
PlatformSupplyControl(
    _InOut_ struct PlatformEntry* entry,
    _In_    uuid_t                principal,
    _InOut_ void*                 buffer,
    _In_    size_t                length);

/**
 * @brief Keep the supply choices (DeviceSupplyManage) of a device only for
 * the process that made them. Choices of an earlier driver of the device do
 * not carry over, so they are forgotten when principal is another process.
 *
 * @param entry Device whose choices are checked.
 * @param principal Process that now drives the device.
 */
__EXTERN void
PlatformSupplyChoicesFor(
    _InOut_ struct PlatformEntry* entry,
    _In_    uuid_t                principal);

/**
 * @brief Forget the supply choices of a device and the process that made
 * them, because the device goes away.
 *
 * @param entry Device whose choices end.
 */
__EXTERN void
PlatformSupplyChoicesClear(
    _InOut_ struct PlatformEntry* entry);

#endif //!__DEVICED_PLATFORM_REQUESTS_SUPPLY_H__
