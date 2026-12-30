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
 * Display rules of the platform bus.
 */

#ifndef __DEVICED_PLATFORM_REQUESTS_DISPLAY_H__
#define __DEVICED_PLATFORM_REQUESTS_DISPLAY_H__

#include <bus/platform/records.h>

/**
 * @brief Handle OSIOCTLREQUEST_DISPLAY_STOP_FIRMWARE: tell the platform
 * firmware to stop driving the display, for the driver of a display scaler.
 * Call with the device busy, and without Bus->Lock and the dependency lock.
 * The request goes to the firmware driver through the controller layer
 * (DmFirmwareStopDisplay), which takes the locks it needs itself.
 *
 * @param entry Device that asks. Only a scaler may ask.
 * @param principal Verified process identity, already checked as the device's driver.
 * @param buffer Reserved uint32_t, which must be zero.
 * @param length Exact buffer size.
 * @return See DeviceDisplayStopFirmware in ddk/devices/display_firmware.h.
 */
__EXTERN oserr_t
PlatformDisplayStopFirmware(
    _InOut_ struct PlatformEntry* entry,
    _In_    uuid_t                principal,
    _In_    const void*           buffer,
    _In_    size_t                length);

#endif //!__DEVICED_PLATFORM_REQUESTS_DISPLAY_H__
