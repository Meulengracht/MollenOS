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
 * Locks: DmGpioIsReady, DmGpioAddUser and DmGpioRemoveUser need the
 * dependency lock. The functions that send a request to the driver
 * (DmGpioSetDirection, DmGpioSetValue, DmGpioGetValue and the ACPI ones)
 * must be called without it and without a bus lock: they take the
 * dependency lock to find the controller and give it back, then hold the
 * controller's operation lock for the request (controller/record.h). The
 * caller of DmGpioSetDirection, DmGpioSetValue or DmGpioGetValue must be a
 * GPIO user of the controller (DmGpioAddUser), which keeps the controller's
 * record while the request is out. The ACPI requests count themselves. A
 * driver call waits up to DM_CONTROLLER_CALL_DEADLINE_MS.
 */

#ifndef __DEVICED_DEPENDENCY_CONTROLLER_GPIO_H__
#define __DEVICED_DEPENDENCY_CONTROLLER_GPIO_H__

#include <os/osdefs.h>

// Line directions for DmGpioSetDirection.
#define DM_GPIO_INPUT  1
#define DM_GPIO_OUTPUT 2

// The functions below return these local errors besides the driver's result:
// OS_ENOENT when no GPIO controller is enabled for the node.
// OS_ENOTCONNECTED when the controller has ended, for example after its
// driver was found gone. The ended controller is no longer called.
// OS_ECONNABORTED when this request found the driver gone. The controller
// ends at the same time.
// OS_ETIMEOUT when the driver did not answer in time.
// OS_EINVALPARAMS for a value other than 0 or 1, or an unknown direction.
// The driver's own result is passed on unchanged, OS_ENOTSUPPORTED included.
// A dependency owner passes it on through DmOwnerDriverResult
// (owners/dependency.h), which turns OS_ENOTSUPPORTED into OS_EDEVFAULT.

/**
 * @brief Set a line's direction. For DM_GPIO_OUTPUT, value is driven
 * before or as the line becomes an output.
 *
 * @param controller Firmware node offset of the GPIO controller.
 * @param line Line number local to the controller.
 * @param direction DM_GPIO_INPUT or DM_GPIO_OUTPUT.
 * @param value Initial output level, 0 or 1. Must be 0 for an input.
 */
__EXTERN oserr_t
DmGpioSetDirection(
    _In_ uint32_t controller,
    _In_ uint32_t line,
    _In_ uint32_t direction,
    _In_ uint32_t value);

/**
 * @brief Drive an output line to 0 or 1.
 */
__EXTERN oserr_t
DmGpioSetValue(
    _In_ uint32_t controller,
    _In_ uint32_t line,
    _In_ uint32_t value);

/**
 * @brief Read a line's present level, 0 or 1.
 *
 * @param value Receives the level on success. Unchanged on failure.
 */
__EXTERN oserr_t
DmGpioGetValue(
    _In_  uint32_t  controller,
    _In_  uint32_t  line,
    _Out_ uint32_t* value);

/**
 * @brief Check whether a GPIO controller is enabled for a node and has not ended.
 * Owners built on GPIO lines use this in their Accepts callback, so a consumer
 * waits until the line can actually be driven.
 *
 * @return Nonzero when requests for the node reach a driver.
 */
__EXTERN int
DmGpioIsReady(
    _In_ uint32_t controller);

/**
 * @brief Record that a dependency owner relies on a GPIO controller.
 * DeviceControllerDisable for GPIO fails with OS_EBUSY while users remain.
 * Call this from Acquire and DmGpioRemoveUser from Release.
 *
 * @return OS_EOK, OS_ENOENT without an enabled GPIO controller, or
 *         OS_ENOTCONNECTED when it has ended.
 */
__EXTERN oserr_t
DmGpioAddUser(
    _In_ uint32_t controller);

/**
 * @brief Drop one user added by DmGpioAddUser. Works after the
 * controller has ended, so consumers can always finish their cleanup.
 */
__EXTERN void
DmGpioRemoveUser(
    _In_ uint32_t controller);

// The GPIO interrupt routes of the ACPI device bus (stage N3 of
// docs/acpi-input-design.md, I8). A controller is named by the namespace
// path of its device (padded segments), a pin by the number of a GpioInt
// descriptor, and flags holds the DEVICE_CONNECTION_GPIO_* bits of that
// descriptor (ddk/devices/connections.h). The same local errors as above
// apply, with the path in place of the node.

/**
 * @brief Ask the controller's driver how the interrupt of a pin reaches the
 * CPU. Changes no hardware.
 *
 * @param resourceIndex Receives the interrupt resource of the controller's
 *                      device that carries the pin. Unchanged on failure.
 * @return OS_EOK for a pin with a line of its own. OS_ENOTSUPPORTED when
 *         the pin has none, also for a route kind deviced does not know.
 */
__EXTERN oserr_t
DmGpioInterruptRouteAcpi(
    _In_  const char* controller,
    _In_  uint32_t    pin,
    _In_  uint32_t    flags,
    _Out_ uint32_t*   resourceIndex);

/**
 * @brief Have the controller's driver set up the hardware between a routed
 * pin and line, the GSIV the consumer gets. A connected pin counts as a
 * user of the controller, so DeviceControllerDisable for GPIO fails with
 * OS_EBUSY until it is disconnected.
 */
__EXTERN oserr_t
DmGpioInterruptConnectAcpi(
    _In_ const char* controller,
    _In_ uint32_t    pin,
    _In_ uint32_t    flags,
    _In_ uint32_t    line);

/**
 * @brief Have the controller's driver undo DmGpioInterruptConnectAcpi. The
 * pin stops counting as a user when the driver answered OS_EOK, when it
 * answered that the pin is not connected (OS_ENOENT, a retry), and when the
 * controller has ended, as nothing can be undone then. The last two return
 * OS_ENOTCONNECTED.
 */
__EXTERN oserr_t
DmGpioInterruptDisconnectAcpi(
    _In_ const char* controller,
    _In_ uint32_t    pin);

#endif //!__DEVICED_DEPENDENCY_CONTROLLER_GPIO_H__
