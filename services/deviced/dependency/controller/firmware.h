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
 * Requests to the platform firmware inside deviced, for the bus code that
 * has checked that a device may ask.
 *
 * A request goes to the driver of the one device that enabled
 * DEVICE_CONTROLLER_FIRMWARE, through the platform firmware contract
 * (contracts/firmware.gr). Every function must be called without the
 * dependency lock and without a bus lock. It finds the controller under the
 * dependency lock, counts the request as a call in flight, and holds the
 * controller's operation lock for the request. The display stop waits up to
 * DM_CONTROLLER_DISPLAY_STOP_DEADLINE_MS (3500 ms) for the driver's answer,
 * see calls.h for why it is longer than the other requests.
 */

#ifndef __DEVICED_DEPENDENCY_CONTROLLER_FIRMWARE_H__
#define __DEVICED_DEPENDENCY_CONTROLLER_FIRMWARE_H__

#include <os/osdefs.h>

// The functions below return these local errors besides the driver's result:
// OS_ENOTCONNECTED when no working controller has DEVICE_CONTROLLER_FIRMWARE
// enabled. Nothing is sent.
// OS_ECONNABORTED when this request found the driver gone. The controller
// ends at the same time, so the next request gives OS_ENOTCONNECTED.
// OS_ETIMEOUT when the driver did not answer within the deadline above.
// OS_EPROTOCOL when the answer could not be decoded.
// The driver's own result is passed on unchanged, OS_ENOTSUPPORTED included.
// A caller that gives OS_ENOTSUPPORTED a meaning of its own changes it with
// DmOwnerDriverResult (owners.h).

/**
 * @brief Tell the platform firmware to stop driving the display. Returns once
 * the firmware driver has answered. Safe to repeat.
 */
__EXTERN oserr_t
DmFirmwareStopDisplay(void);

#endif //!__DEVICED_DEPENDENCY_CONTROLLER_FIRMWARE_H__
