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
 * The device list of the driver (device.c): setting up and tearing down the
 * RP1 blocks that deviced registers, and the service lock that the clock
 * requests in service.c take to reach a block.
 */

#ifndef __RP1_DEVICE_H__
#define __RP1_DEVICE_H__

#include <os/osdefs.h>

#include "clocks.h"
#include "gpio.h"

/**
 * @brief Initialize the device list locks. Must be called once, before any
 * other function of this header.
 */
__EXTERN void
Rp1DeviceInitialize(void);

/**
 * @brief Add an RP1 block to the device list and set it up. The kind of
 * block comes from the compatible of its node. The order of the setup is
 * described at the top of device.c. A failed setup is logged and torn down
 * again. A teardown that does not finish keeps the block on the list, and the
 * next Rp1DeviceUnregister for it tries again.
 *
 * @param deviceId Device ID that deviced gave the block.
 */
__EXTERN void
Rp1DeviceRegister(
    _In_ uuid_t deviceId);

/**
 * @brief Tear down an RP1 block and remove it from the device list.
 *
 * @param deviceId Device ID that deviced gave the block.
 * @return OS_EOK when the block is released, OS_ENOENT when the driver has no
 *         such block, or the error of the teardown step that failed. The
 *         block then stays on the list.
 */
__EXTERN oserr_t
Rp1DeviceUnregister(
    _In_ uuid_t deviceId);

/**
 * @brief Make one teardown attempt for every block on the list, used when
 * the module unloads. A block whose teardown does not finish is logged and
 * keeps its resources.
 */
__EXTERN void
Rp1DeviceReleaseAll(void);

/**
 * @brief Take the service lock and find a clock block that serves requests.
 * The lock is taken in every case, also when NULL is returned, so every call
 * must be followed by one Rp1DeviceUnlock. While the lock is held, the block
 * cannot stop serving and its registers stay mapped.
 *
 * @param deviceId Device that deviced names in a clock request.
 * @return The clock block, or NULL when the driver has no such device, the
 *         device is not a clock block, or it does not serve requests at this
 *         time.
 */
__EXTERN Rp1ClockBlock_t*
Rp1DeviceLockClocks(
    _In_ uuid_t deviceId);

/**
 * @brief Take the service lock and find a GPIO block that serves requests.
 * Always takes the lock, even when NULL is returned, so every call must be
 * paired with one Rp1DeviceUnlock.
 *
 * @param deviceId Device ID named in a GPIO or pin request.
 * @return The GPIO block, or NULL when unknown, not a GPIO block, or not serving.
 */
__EXTERN Rp1GpioBlock_t*
Rp1DeviceLockGpio(
    _In_ uuid_t deviceId);

/**
 * @brief Release the service lock taken by Rp1DeviceLockClocks.
 */
__EXTERN void
Rp1DeviceUnlock(void);

#endif //!__RP1_DEVICE_H__
