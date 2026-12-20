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
 * The device list of the driver (device.c): registering and releasing
 * mailbox devices, the cleanup job for teardowns that did not finish, and the
 * service lock that the GPIO, clock and firmware requests in service.c take
 * to reach a device.
 */

#ifndef __RPI_FIRMWARE_DEVICE_H__
#define __RPI_FIRMWARE_DEVICE_H__

#include <os/osdefs.h>

#include "firmware.h"

/**
 * @brief Initialize the two device list locks. Must be called once, before
 * any other function of this header.
 */
__EXTERN void
RpiDeviceInitialize(void);

/**
 * @brief Queue the cleanup job. Once a second it tries again to tear down the
 * devices whose teardown did not finish.
 *
 * @return OS_EOK when the job is queued, or OS_EOOM when queueing failed.
 */
__EXTERN oserr_t
RpiDeviceStartCleanupJob(void);

/**
 * @brief Cancel the cleanup job and wait for it to end. Does nothing when the
 * job was never queued.
 *
 * @return OS_EOK when the job has ended, or OS_EUNKNOWN when cancelling it or
 *         waiting for it failed. The failure is logged.
 */
__EXTERN oserr_t
RpiDeviceStopCleanupJob(void);

/**
 * @brief Add a mailbox device to the device list and set it up. The order of
 * the setup is described at the top of device.c. A failed setup is logged and
 * released again, and a release that does not finish is left to the cleanup
 * job.
 *
 * @param deviceId Device ID that deviced gave the mailbox device.
 */
__EXTERN void
RpiDeviceRegister(
    _In_ uuid_t deviceId);

/**
 * @brief Tear down a mailbox device and remove it from the device list.
 *
 * @param deviceId Device ID that deviced gave the mailbox device.
 * @return OS_EOK when the device is released, OS_ENOENT when the driver has
 *         no such device, or the error of the teardown step that failed. The
 *         device then stays on the list, and the cleanup job tries again.
 */
__EXTERN oserr_t
RpiDeviceUnregister(
    _In_ uuid_t deviceId);

/**
 * @brief Make one teardown attempt for every device on the list, used when
 * the module unloads. The cleanup job must be stopped first. A device whose
 * teardown does not finish is logged and keeps its resources.
 */
__EXTERN void
RpiDeviceReleaseAll(void);

/**
 * @brief Take the service lock and find a device that serves requests.
 * The lock is taken in every case, also when NULL is returned, so every call
 * must be followed by one RpiDeviceUnlock. While the lock is held, the device
 * cannot stop serving and its state cannot be released.
 *
 * @param deviceId Device that deviced names in a GPIO, clock or firmware request.
 * @return State of the device, or NULL when the driver has no such device or
 *         the device does not serve requests at this time.
 */
__EXTERN RpiFirmware_t*
RpiDeviceLockServing(
    _In_ uuid_t deviceId);

/**
 * @brief Release the service lock taken by RpiDeviceLockServing.
 */
__EXTERN void
RpiDeviceUnlock(void);

#endif //!__RPI_FIRMWARE_DEVICE_H__
