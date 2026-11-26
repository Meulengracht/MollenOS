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
 * The device operations of a platform device. See device.c.
 */

#ifndef __DEVICED_PLATFORM_REQUESTS_DEVICE_H__
#define __DEVICED_PLATFORM_REQUESTS_DEVICE_H__

#include <device-bus.h>

// The device operations of every platform device. The context of a
// registration that uses them is the device's struct PlatformEntry.
extern const DmDeviceBusOperations_t g_platformDeviceOperations;

#endif //!__DEVICED_PLATFORM_REQUESTS_DEVICE_H__
