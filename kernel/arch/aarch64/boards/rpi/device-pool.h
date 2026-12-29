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
 * Report of the device pool size of the Raspberry Pi. See device-pool.c.
 */

#ifndef __VALI_AARCH64_RPI_DEVICE_POOL_H__
#define __VALI_AARCH64_RPI_DEVICE_POOL_H__

#include <os/osdefs.h>

/**
 * @brief Logs one warning when the device pool got a smaller size than the
 * board prefers, because no free RAM region could hold the preferred size.
 *
 * Arm64BoardFindDevicePool chooses the pool before logging is up, so it only
 * saves the two sizes. This prints them. It prints nothing when the preferred
 * size was used, or when no size fits. ArchMmuGetDevicePool logs that last case.
 * Must be called once, after memory setup.
 */
__EXTERN void
RpiDevicePoolReport(void);

#endif //!__VALI_AARCH64_RPI_DEVICE_POOL_H__
