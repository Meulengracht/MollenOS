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

#ifndef __DEVICED_PLATFORM_CONTROLLER_CONTROLLER_H__
#define __DEVICED_PLATFORM_CONTROLLER_CONTROLLER_H__

#include <bus/platform/records.h>

/**
 * @brief Handle OSIOCTLREQUEST_CONTROLLER_ENABLE and OSIOCTLREQUEST_CONTROLLER_DISABLE.
 * The caller must hold Bus->Lock.
 *
 * @param entry Controller's device.
 * @param principal Verified process identity, already checked as the device's driver.
 * @param request One of the two controller requests.
 * @param buffer DeviceControllerRequest.
 * @param length Exact wire size.
 * @return See DeviceControllerEnable and DeviceControllerDisable in ddk/devices/controller.h.
 */
__EXTERN oserr_t
PlatformControllerControl(
    _InOut_ struct PlatformEntry* entry,
    _In_    uuid_t                principal,
    _In_    enum OSIOCtlRequest   request,
    _In_    void*                 buffer,
    _In_    size_t                length);

/**
 * @brief End a device's controller because the device is going away.
 * Later requests fail with OS_ENOTCONNECTED. The record is freed once no other
 * device uses it. The caller must hold Bus->Lock.
 *
 * @param entry Device whose controller ends. Nothing happens without one.
 */
__EXTERN void
PlatformControllerEndLocked(
    _InOut_ struct PlatformEntry* entry);

/**
 * @brief Free ended controller records that no other device uses any more.
 * The caller must hold Bus->Lock.
 *
 * @param bus Bus whose entries are checked.
 */
__EXTERN void
PlatformControllerCollectLocked(
    _In_ struct PlatformBus* bus);

#endif //!__DEVICED_PLATFORM_CONTROLLER_CONTROLLER_H__
