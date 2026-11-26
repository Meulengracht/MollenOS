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
 * Clock requests from the driver of a platform device. See clock.c.
 */

#ifndef __DEVICED_PLATFORM_REQUESTS_CLOCK_H__
#define __DEVICED_PLATFORM_REQUESTS_CLOCK_H__

#include <bus/platform/records.h>

/**
 * @brief Handle OSIOCTLREQUEST_CLOCK_RATE. The caller must hold Bus->Lock.
 *
 * @param entry Device whose clock is named.
 * @param principal Verified process identity, already checked as the device's driver.
 * @param buffer DeviceClockRequest. The rate is written back into it.
 * @param length Exact wire size.
 * @return See DeviceClockGetRate in ddk/devices/clock.h.
 */
__EXTERN oserr_t
PlatformClockRate(
    _InOut_ struct PlatformEntry* entry,
    _In_    uuid_t                principal,
    _InOut_ void*                 buffer,
    _In_    size_t                length);

#endif //!__DEVICED_PLATFORM_REQUESTS_CLOCK_H__
