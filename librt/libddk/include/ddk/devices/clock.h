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
 * Clock queries and minimum rate requests for drivers of platform devices.
 */

#ifndef __DDK_CLOCK_H__
#define __DDK_CLOCK_H__

#include <ddk/ddkdefs.h>

_CODE_BEGIN

/**
 * @brief Wire format of OSIOCTLREQUEST_CLOCK_RATE and
 * OSIOCTLREQUEST_CLOCK_MIN_RATE.
 * Index selects the clock by its position in the device's "clocks" property,
 * starting at zero. Reserved must be zero. In a rate read Rate must be zero
 * in the request. In a minimum rate request Rate holds the asked rate in Hz
 * and must not be zero. deviced writes the rate the clock has, in Hz, to Rate.
 */
struct DeviceClockRequest {
    uint32_t Index;
    uint32_t Reserved;
    uint64_t Rate;
};

/**
 * @brief Read the rate of one clock of a prepared device.
 * DevicePrepare has started the clock. The rate comes from the clock
 * controller driver, or from the "clock-frequency" property of a fixed clock.
 * Use it to compute divisors, for example the SD card clock divisor.
 *
 * @param device Prepared device assigned to this driver.
 * @param index Position of the clock in the device's "clocks" property.
 * @param hz Receives the rate in Hz on success. Unchanged on failure.
 * @return OS_EOK on success.
 *         OS_EINVALPARAMS for a missing output pointer.
 *         OS_EPERMISSIONS when the caller is not the device's driver.
 *         OS_EBUSY before DevicePrepare.
 *         OS_ENOENT when the device has no clock at that position.
 *         OS_ENOTSUPPORTED when the clock's owner cannot report a rate.
 *         OS_ETIMEOUT, OS_ENOTCONNECTED or the driver's error when the clock
 *         controller driver failed to answer. A driver error of
 *         OS_ENOTSUPPORTED comes back as OS_EDEVFAULT.
 *         OS_EPROTOCOL when the request or its answer could not be transported.
 */
DDKDECL(oserr_t,
DeviceClockGetRate(
    _In_  uuid_t    device,
    _In_  uint32_t  index,
    _Out_ uint64_t* hz));

/**
 * @brief Make one clock of a prepared device run at hz or faster.
 * A clock that already runs at hz or faster is left as it is. A slower clock
 * is set to hz by its clock controller driver. The call never makes a clock
 * slower. Nothing lowers the clock again later, also not when the device
 * stops: deviced keeps no record of the rates drivers asked for, because a
 * rate that is only ever raised needs none. The cost is that a raised clock
 * stays fast until the next boot. Use it for clocks that must keep up with a
 * rate the device needs, for example the HDMI clocks of a display mode.
 *
 * @param device Prepared device assigned to this driver.
 * @param index Position of the clock in the device's "clocks" property.
 * @param hz Lowest acceptable rate in Hz. Must not be zero.
 * @param actualHz Receives the rate the clock has afterwards, in Hz, on
 *                 success. It is hz or more. Unchanged on failure.
 * @return OS_EOK on success.
 *         OS_EINVALPARAMS for a missing output pointer or a rate of zero.
 *         OS_EPERMISSIONS when the caller is not the device's driver.
 *         OS_EBUSY before DevicePrepare.
 *         OS_ENOENT when the device has no clock at that position.
 *         OS_ENOTSUPPORTED for a fixed clock (one with a "clock-frequency"
 *         property and no controller), for a clock whose owner cannot change
 *         its rate, and on buses that do not take this request.
 *         OS_ETIMEOUT, OS_ENOTCONNECTED or the driver's error when the clock
 *         controller driver failed to answer or could not reach the rate. A
 *         driver error of OS_ENOTSUPPORTED comes back as OS_EDEVFAULT.
 *         OS_EPROTOCOL when the request or its answer could not be
 *         transported, or the answer gives a rate below hz.
 */
DDKDECL(oserr_t,
DeviceClockSetMinRate(
    _In_  uuid_t    device,
    _In_  uint32_t  index,
    _In_  uint64_t  hz,
    _Out_ uint64_t* actualHz));

_CODE_END

#endif //!__DDK_CLOCK_H__
