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
 * Devices that work as GPIO or clock controllers for other devices. See
 * controller.c, and gpio.h for the GPIO lines such a controller offers.
 */

#ifndef __DEVICED_DEPENDENCY_CONTROLLER_CONTROLLER_H__
#define __DEVICED_DEPENDENCY_CONTROLLER_CONTROLLER_H__

#include <dependency/consumer/consumer.h>
#include <os/types/device.h>

/**
 * @brief Handle OSIOCTLREQUEST_CONTROLLER_ENABLE and OSIOCTLREQUEST_CONTROLLER_DISABLE.
 * After a successful enable, the caller has its bus release the devices that
 * waited for the new owners (PlatformWaitingRelease for the platform bus).
 *
 * @param consumer Controller's device.
 * @param deviceId Registry ID of the controller's device. The contracts take
 *                 it as their first argument.
 * @param principal Verified process identity, already checked as the device's driver.
 * @param request One of the two controller requests.
 * @param buffer DeviceControllerRequest.
 * @param length Exact wire size.
 * @return See DeviceControllerEnable and DeviceControllerDisable in ddk/devices/controller.h.
 */
__EXTERN oserr_t
DmControllerControl(
    _InOut_ struct DmDependencyConsumer* consumer,
    _In_    uuid_t                       deviceId,
    _In_    uuid_t                       principal,
    _In_    enum OSIOCtlRequest          request,
    _In_    void*                        buffer,
    _In_    size_t                       length);

/**
 * @brief End a device's controller because the device is going away.
 * Later requests fail with OS_ENOTCONNECTED. The record is freed once no other
 * device uses it.
 *
 * @param consumer Device whose controller ends. Nothing happens without one.
 */
__EXTERN void
DmControllerEnd(
    _InOut_ struct DmDependencyConsumer* consumer);

/**
 * @brief Free ended controller records that no other device uses any more.
 * The records of every bus are checked.
 */
__EXTERN void
DmControllerCollect(void);

/**
 * @brief Check whether a driver serves a device that works as a GPIO or clock
 * controller for other devices. A system shutdown stops such a driver after
 * the drivers that do not, because the devices of those drivers may use its
 * GPIO lines and clocks, also through the supplies that deviced switches with
 * them. A controller that has ended does not count.
 *
 * @param driverHandle Endpoint of the driver, as the device registry keeps it.
 * @return Nonzero when a working controller's requests go to this driver.
 */
__EXTERN int
DmControllerServedBy(
    _In_ uuid_t driverHandle);

#endif //!__DEVICED_DEPENDENCY_CONTROLLER_CONTROLLER_H__
