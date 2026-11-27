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
 * The device list of the driver (device.c): setting up and tearing down GPIO
 * blocks, and the service lock that the GPIO requests in main.c take to
 * reach a block.
 */

#ifndef __BRCMSTB_GPIO_DEVICE_H__
#define __BRCMSTB_GPIO_DEVICE_H__

#include <os/osdefs.h>

#include "gio.h"

/**
 * @brief Initialize the device list locks. Must be called once, before any
 * other function of this header.
 */
__EXTERN void
GioDeviceInitialize(void);

/**
 * @brief Add a GPIO block to the device list and set it up. The order of the
 * setup is described at the top of device.c. A failed setup is logged and
 * torn down again. A teardown that does not finish keeps the block on the
 * list, and the next GioDeviceUnregister for it tries again.
 *
 * @param deviceId Device ID that deviced gave the block.
 */
__EXTERN void
GioDeviceRegister(
    _In_ uuid_t deviceId);

/**
 * @brief Tear down a GPIO block and remove it from the device list.
 *
 * @param deviceId Device ID that deviced gave the block.
 * @return OS_EOK when the block is released, OS_ENOENT when the driver has no
 *         such block, or the error of the teardown step that failed. The
 *         block then stays on the list.
 */
__EXTERN oserr_t
GioDeviceUnregister(
    _In_ uuid_t deviceId);

/**
 * @brief Make one teardown attempt for every block on the list, used when
 * the module unloads. A block whose teardown does not finish is logged and
 * keeps its resources.
 */
__EXTERN void
GioDeviceReleaseAll(void);

/**
 * @brief Take the service lock and find a block that serves requests.
 * The lock is taken in every case, also when NULL is returned, so every call
 * must be followed by one GioDeviceUnlock. While the lock is held, the block
 * cannot stop serving and its registers stay mapped.
 *
 * @param deviceId Device that deviced names in a GPIO request.
 * @return The block, or NULL when the driver has no such block or the block
 *         does not serve requests at this time.
 */
__EXTERN GioBlock_t*
GioDeviceLockServing(
    _In_ uuid_t deviceId);

/**
 * @brief Release the service lock taken by GioDeviceLockServing.
 */
__EXTERN void
GioDeviceUnlock(void);

#endif //!__BRCMSTB_GPIO_DEVICE_H__
