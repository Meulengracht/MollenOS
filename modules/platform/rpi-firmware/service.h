/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * The GPIO and clock controller requests from deviced (service.c), and the one
 * thing they need from the device list in main.c: the firmware state of a
 * device that serves requests, held under the service lock.
 */

#ifndef __RPI_FIRMWARE_SERVICE_H__
#define __RPI_FIRMWARE_SERVICE_H__

#include <os/osdefs.h>

#include "firmware.h"

/**
 * @brief Take the service lock and find a device that serves requests.
 * The lock is taken in every case, also when NULL is returned, so every call
 * must be followed by one RpiServiceUnlock. While the lock is held, the device
 * cannot stop serving and its state cannot be released.
 *
 * @param deviceId Device that deviced names in a GPIO or clock request.
 * @return State of the device, or NULL when the driver has no such device or
 *         the device does not serve requests at this time.
 */
__EXTERN RpiFirmware_t*
RpiServiceLockDevice(
    _In_ uuid_t deviceId);

/**
 * @brief Release the service lock taken by RpiServiceLockDevice.
 */
__EXTERN void
RpiServiceUnlock(void);

#endif //!__RPI_FIRMWARE_SERVICE_H__
