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
 * Lets a driver's device work as a controller (GPIO, clock, I2C, pin, reset or
 * power domain) for other devices, or as the way to the platform firmware.
 */

#ifndef __DDK_DEVICES_CONTROLLER_H__
#define __DDK_DEVICES_CONTROLLER_H__

#include <ddk/ddkdefs.h>
#include <ddk/types/device_ioctl.h>

_CODE_BEGIN

/**
 * @brief Tell deviced that this device now works as a GPIO controller, a clock
 * controller, a way to the platform firmware, or any mix of them, so deviced
 * may send its driver requests.
 *
 * Call this after DevicePrepare succeeded and after the driver's GPIO, clock
 * or firmware server is ready to answer. deviced may send requests before this
 * function returns, when it hands a waiting device to its driver.
 *
 * How deviced finds the controller nodes behind the device, from standard
 * device tree properties and the driver's manifest:
 * - A client node is an enabled node whose "mboxes" property names this
 *   device. Its enabled direct children are the candidates. When the manifest
 *   lists "controller-compatibles", a candidate must have one of them.
 * - GPIO: the device's own node if it has a "gpio-controller" property.
 *   Otherwise the candidate with a "gpio-controller" property.
 * - Clock: the device's own node if it has a "#clock-cells" property.
 *   Otherwise the candidate with a "#clock-cells" property. Then the
 *   manifest's "clock-routes": clocks that consumers name through another
 *   node, while this driver controls them under its own number.
 * - Reset: the device's own node if it has a "#reset-cells" property.
 *   Otherwise the candidate with a "#reset-cells" property. There are no
 *   routes for reset lines.
 * - Power domain: the same rule with "#power-domain-cells".
 * - I2C: always the device's own node. No property is checked, because an
 *   I2C controller node has none that every tree sets.
 * - Firmware: the device must have at least one client node. On a Raspberry
 *   Pi that is the firmware node, which names the mailbox in "mboxes".
 *   Another device that has this kind enabled already fails the call with
 *   OS_EEXISTS, so firmware requests always go to one driver.
 * Two candidates of one kind are ambiguous and fail the call.
 *
 * A device of the ACPI device bus is its own controller: deviced keys the
 * controller by the device's namespace path, which the connections of
 * other devices name in their _CRS. It may enable DEVICE_CONTROLLER_GPIO
 * and DEVICE_CONTROLLER_I2C. The other kinds answer OS_ENOTSUPPORTED there.
 * A GPIO controller of that bus gets interrupt_route, interrupt_connect and
 * interrupt_disconnect requests only (contracts/gpio.gr).
 *
 * A PCI function works as the controller of its ACPI node's path. deviced finds
 * the node, and the request names no path. Only DEVICE_CONTROLLER_I2C is
 * accepted there. The other kinds, and every kind for a function without a
 * node, answer OS_ENOTSUPPORTED.
 *
 * While enabled, the driver must answer every GPIO, clock, pin, reset, power
 * domain and firmware request without calling deviced. deviced waits for the
 * answer with the operation lock of the controller held, and stops waiting
 * after a short deadline. It holds no bus lock meanwhile, but the device that
 * asked stays busy and every other operation on the same controller waits. A
 * call from the driver for its own device, or one that needs this controller,
 * would hang until the deadline. DeviceStop on the controller's device fails
 * with OS_EBUSY until every kind is disabled again.
 *
 * Enabling a kind that is already enabled fails with OS_EEXISTS. Another kind
 * can be enabled later with a second call.
 *
 * @param device Device assigned to this driver. It must be prepared.
 * @param kinds Any mix of DEVICE_CONTROLLER_GPIO, DEVICE_CONTROLLER_CLOCK,
 *              DEVICE_CONTROLLER_FIRMWARE, DEVICE_CONTROLLER_I2C,
 *              DEVICE_CONTROLLER_PINS, DEVICE_CONTROLLER_RESET and
 *              DEVICE_CONTROLLER_POWER_DOMAIN.
 * @return OS_EOK when deviced accepted every requested kind.
 *         OS_EINVALPARAMS for an empty or unknown kinds mask.
 *         OS_EPERMISSIONS when the caller is not the device's driver.
 *         OS_EBUSY before DevicePrepare, or while an earlier controller of this
 *         device, ended by deviced, still has users.
 *         OS_EEXISTS when a requested kind is already enabled, another
 *         device already acts for the same controller node, or another
 *         device already has DEVICE_CONTROLLER_FIRMWARE enabled.
 *         OS_ENOENT when the firmware description has no controller of a
 *         requested kind behind this device.
 *         OS_ENOTSUPPORTED for a kind that the bus of the device does not
 *         allow, or for a controller description deviced cannot use, such
 *         as a "#gpio-cells" value other than 2, two candidates of one
 *         kind, or a clock route that matches two nodes.
 */
DDKDECL(oserr_t,
DeviceControllerEnable(
    _In_ uuid_t   device,
    _In_ uint32_t kinds));

/**
 * @brief Tell deviced that this device no longer works as a GPIO controller,
 * a clock controller, a way to the platform firmware, or any mix of them.
 * Disable every kind before stopping the device or exiting. deviced also ends
 * the controller by itself when the device is removed, or when a request fails
 * because the driver is gone. Later requests then fail with OS_ENOTCONNECTED
 * inside deviced instead of reaching the driver.
 *
 * Nothing changes when the call fails.
 *
 * @param device Controller's device.
 * @param kinds Any mix of DEVICE_CONTROLLER_GPIO, DEVICE_CONTROLLER_CLOCK,
 *              DEVICE_CONTROLLER_FIRMWARE, DEVICE_CONTROLLER_I2C,
 *              DEVICE_CONTROLLER_PINS, DEVICE_CONTROLLER_RESET and
 *              DEVICE_CONTROLLER_POWER_DOMAIN.
 * @return OS_EOK when every requested kind was disabled.
 *         OS_EINVALPARAMS for an empty or unknown kinds mask.
 *         OS_EBUSY while another device still uses a clock, GPIO line,
 *         pin state, reset line, power domain or the I2C controller of a
 *         requested kind. Stop those users first and retry. deviced does
 *         not count the users of an I2C controller of the ACPI device bus or
 *         of a PCI function.
 *         OS_ENOENT when a requested kind is not enabled.
 *         OS_EPERMISSIONS when the caller is not the device's driver.
 */
DDKDECL(oserr_t,
DeviceControllerDisable(
    _In_ uuid_t   device,
    _In_ uint32_t kinds));

_CODE_END

#endif //!__DDK_DEVICES_CONTROLLER_H__
