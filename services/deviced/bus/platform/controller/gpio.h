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
 * GPIO lines inside deviced, for code such as regulators that drives board
 * lines on behalf of other devices.
 *
 * A line is named by the firmware node of its GPIO controller and a line
 * number local to that controller, exactly as in a decoded FdtGpioLine. The
 * request goes to the controller driver that enabled DEVICE_CONTROLLER_GPIO
 * for that node. Values are wire levels, 0 or 1. Callers apply the active-low
 * flag from the firmware reference themselves.
 *
 * Every function must be called with the platform bus lock held. That is the
 * normal case, because dependency owner callbacks already run under it. The
 * driver call waits up to PLATFORM_CONTROLLER_CALL_DEADLINE_MS.
 */

#ifndef __DEVICED_PLATFORM_CONTROLLER_GPIO_H__
#define __DEVICED_PLATFORM_CONTROLLER_GPIO_H__

#include <os/osdefs.h>

struct PlatformBus;

// Line directions for PlatformGpioSetDirection.
#define PLATFORM_GPIO_INPUT  1
#define PLATFORM_GPIO_OUTPUT 2

// The functions below return these local errors besides the driver's result:
// OS_ENOENT when no GPIO controller is enabled for the node.
// OS_ENOTCONNECTED when the controller has ended, for example after its
// driver was found gone. The ended controller is no longer called.
// OS_ECONNABORTED when this request found the driver gone. The controller
// ends at the same time.
// OS_ETIMEOUT when the driver did not answer in time.
// OS_EINVALPARAMS for a value other than 0 or 1, or an unknown direction.
// The driver's own result is passed on unchanged, OS_ENOTSUPPORTED included.
// A dependency owner passes it on through PlatformOwnerDriverResult
// (owners/dependency.h), which turns OS_ENOTSUPPORTED into OS_EDEVFAULT.

/**
 * @brief Set a line's direction. For PLATFORM_GPIO_OUTPUT, value is driven
 * before or as the line becomes an output.
 *
 * @param bus Platform bus. The caller holds its lock.
 * @param controller Firmware node offset of the GPIO controller.
 * @param line Line number local to the controller.
 * @param direction PLATFORM_GPIO_INPUT or PLATFORM_GPIO_OUTPUT.
 * @param value Initial output level, 0 or 1. Must be 0 for an input.
 */
__EXTERN oserr_t
PlatformGpioSetDirection(
    _In_ struct PlatformBus* bus,
    _In_ uint32_t            controller,
    _In_ uint32_t            line,
    _In_ uint32_t            direction,
    _In_ uint32_t            value);

/**
 * @brief Drive an output line to 0 or 1.
 */
__EXTERN oserr_t
PlatformGpioSetValue(
    _In_ struct PlatformBus* bus,
    _In_ uint32_t            controller,
    _In_ uint32_t            line,
    _In_ uint32_t            value);

/**
 * @brief Read a line's present level, 0 or 1.
 *
 * @param value Receives the level on success. Unchanged on failure.
 */
__EXTERN oserr_t
PlatformGpioGetValue(
    _In_  struct PlatformBus* bus,
    _In_  uint32_t            controller,
    _In_  uint32_t            line,
    _Out_ uint32_t*           value);

/**
 * @brief Check whether a GPIO controller is enabled for a node and has not ended.
 * Owners built on GPIO lines use this in their Accepts callback, so a consumer
 * waits until the line can actually be driven.
 *
 * @return Nonzero when requests for the node reach a driver.
 */
__EXTERN int
PlatformGpioIsReady(
    _In_ struct PlatformBus* bus,
    _In_ uint32_t            controller);

/**
 * @brief Record that a dependency owner relies on a GPIO controller.
 * DeviceControllerDisable for GPIO fails with OS_EBUSY while users remain.
 * Call this from Acquire and PlatformGpioRemoveUser from Release.
 *
 * @return OS_EOK, OS_ENOENT without an enabled GPIO controller, or
 *         OS_ENOTCONNECTED when it has ended.
 */
__EXTERN oserr_t
PlatformGpioAddUser(
    _In_ struct PlatformBus* bus,
    _In_ uint32_t            controller);

/**
 * @brief Drop one user added by PlatformGpioAddUser. Works after the
 * controller has ended, so consumers can always finish their cleanup.
 */
__EXTERN void
PlatformGpioRemoveUser(
    _In_ struct PlatformBus* bus,
    _In_ uint32_t            controller);

#endif //!__DEVICED_PLATFORM_CONTROLLER_GPIO_H__
