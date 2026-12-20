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
 * blocks of the SoC, and the service lock that the requests in service.c
 * take to reach a block.
 */

#ifndef __BRCM_SOC_DEVICE_H__
#define __BRCM_SOC_DEVICE_H__

#include <os/osdefs.h>

#include "dvp.h"
#include "gio.h"
#include "pm.h"

/**
 * @brief The block behind a reset request: a dvp block or a pm block. At
 * most one of the two is set.
 */
typedef struct BrcmSocResetBlock {
    DvpBlock_t* Dvp;
    PmBlock_t*  Pm;
} BrcmSocResetBlock_t;

/**
 * @brief Initialize the device list locks. Must be called once, before any
 * other function of this header.
 */
__EXTERN void
BrcmSocDeviceInitialize(void);

/**
 * @brief Add a block of the SoC to the device list and set it up. The kind
 * of block comes from the compatible of its node. The order of the setup is
 * described at the top of device.c. A failed setup is logged and torn down
 * again. A teardown that does not finish keeps the block on the list, and the
 * next BrcmSocDeviceUnregister for it tries again.
 *
 * @param deviceId Device ID that deviced gave the block.
 */
__EXTERN void
BrcmSocDeviceRegister(
    _In_ uuid_t deviceId);

/**
 * @brief Tear down a block and remove it from the device list.
 *
 * @param deviceId Device ID that deviced gave the block.
 * @return OS_EOK when the block is released, OS_ENOENT when the driver has no
 *         such block, or the error of the teardown step that failed. The
 *         block then stays on the list.
 */
__EXTERN oserr_t
BrcmSocDeviceUnregister(
    _In_ uuid_t deviceId);

/**
 * @brief Make one teardown attempt for every block on the list, used when
 * the module unloads. A block whose teardown does not finish is logged and
 * keeps its resources.
 */
__EXTERN void
BrcmSocDeviceReleaseAll(void);

/**
 * @brief Take the service lock and find a GPIO block that serves requests.
 * The lock is taken in every case, also when NULL is returned, so every call
 * must be followed by one BrcmSocDeviceUnlock. While the lock is held, the
 * block cannot stop serving and its registers stay mapped.
 *
 * @param deviceId Device that deviced names in a GPIO request.
 * @return The GPIO block, or NULL when the driver has no such device, the
 *         device is not a GPIO block, or it does not serve requests at this
 *         time.
 */
__EXTERN GioBlock_t*
BrcmSocDeviceLockGpio(
    _In_ uuid_t deviceId);

/**
 * @brief Take the service lock and find a dvp block that serves requests.
 * Always takes the lock, even when NULL is returned, so every call must be
 * paired with one BrcmSocDeviceUnlock.
 *
 * @param deviceId Device that deviced names in a reset or clock request.
 * @return The dvp block, or NULL when the driver has no such device, the
 *         device is not a dvp block, or it does not serve requests at this
 *         time.
 */
__EXTERN DvpBlock_t*
BrcmSocDeviceLockDvp(
    _In_ uuid_t deviceId);

/**
 * @brief Take the service lock and find a pm block that serves requests.
 * Always takes the lock, even when NULL is returned, so every call must be
 * paired with one BrcmSocDeviceUnlock.
 *
 * @param deviceId Device that deviced names in a power domain request.
 * @return The pm block, or NULL when the driver has no such device, the
 *         device is not a pm block, or it does not serve requests at this
 *         time.
 */
__EXTERN PmBlock_t*
BrcmSocDeviceLockPm(
    _In_ uuid_t deviceId);

/**
 * @brief Take the service lock and find the block of a reset request: a dvp
 * block or a pm block that serves requests. Always takes the lock, so every
 * call must be paired with one BrcmSocDeviceUnlock.
 *
 * @param deviceId Device that deviced names in a reset request.
 * @return The block, with both members NULL when the driver has no such
 *         device, the device has no reset lines, or it does not serve
 *         requests at this time.
 */
__EXTERN BrcmSocResetBlock_t
BrcmSocDeviceLockReset(
    _In_ uuid_t deviceId);

/**
 * @brief Release the service lock taken by one of the lock functions above.
 */
__EXTERN void
BrcmSocDeviceUnlock(void);

#endif //!__BRCM_SOC_DEVICE_H__
