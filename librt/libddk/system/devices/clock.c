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
 * Wrappers for OSIOCTLREQUEST_CLOCK_RATE and OSIOCTLREQUEST_CLOCK_MIN_RATE.
 */

#include <ddk/devices/clock.h>
#include <os/device.h>

oserr_t
DeviceClockGetRate(
    _In_  uuid_t    device,
    _In_  uint32_t  index,
    _Out_ uint64_t* hz)
{
    struct DeviceClockRequest request = { .Index = index };
    oserr_t                   status;

    if (hz == NULL) {
        return OS_EINVALPARAMS;
    }

    status = OSDeviceIOCtl(
        device,
        OSIOCTLREQUEST_CLOCK_RATE,
        &request,
        sizeof(struct DeviceClockRequest)
    );
    if (status != OS_EOK) {
        return status;
    }

    // A running clock never has a rate of zero. Treat it as a broken answer
    // instead of letting the driver divide by it.
    if (request.Rate == 0) {
        return OS_EPROTOCOL;
    }
    *hz = request.Rate;
    return OS_EOK;
}

oserr_t
DeviceClockSetMinRate(
    _In_  uuid_t    device,
    _In_  uint32_t  index,
    _In_  uint64_t  hz,
    _Out_ uint64_t* actualHz)
{
    struct DeviceClockRequest request = { .Index = index, .Rate = hz };
    oserr_t                   status;

    if (hz == 0 || actualHz == NULL) {
        return OS_EINVALPARAMS;
    }

    status = OSDeviceIOCtl(
        device,
        OSIOCTLREQUEST_CLOCK_MIN_RATE,
        &request,
        sizeof(struct DeviceClockRequest)
    );
    if (status != OS_EOK) {
        return status;
    }

    // deviced and the controller driver both promise a rate of hz or more.
    // A lower rate is a broken answer. The driver would otherwise run its
    // device on a clock that is too slow.
    if (request.Rate < hz) {
        return OS_EPROTOCOL;
    }
    *actualHz = request.Rate;
    return OS_EOK;
}
