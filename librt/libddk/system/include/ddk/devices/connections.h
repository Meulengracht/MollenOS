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
 * The connections of a device to the controllers it is wired to (stage N3 of
 * docs/acpi-input-design.md, and section 4.9 of
 * docs/display-modes-hotplug-design.md for a device of a device tree).
 *
 * The _CRS of an ACPI device can name other devices it is wired to: a GPIO
 * controller (GpioInt, GpioIo) or a serial bus controller (I2cSerialBusV2,
 * SpiSerialBusV2, UartSerialBusV2). The ACPI device bus keeps them in _CRS
 * order, and a driver asks for them one at a time with
 * OSIOCTLREQUEST_DEVICE_CONNECTIONS. The same answer carries the number of
 * connections and of Interrupt descriptors of the device and their GSIVs.
 * A value that only some devices have, such as the HID descriptor register
 * of a HID over I2C device (_DSM) or the bus speed table of a Qualcomm I2C
 * controller (CLKD), the driver evaluates itself (ddk/devices/acpi_evaluate.h).
 * Version 2 of the answer, since 2026-12-21, no longer carries those two.
 *
 * A GpioInt connection whose GPIO controller gives the pin a line of its
 * own becomes one more interrupt line of the device. Its InterruptIndex is
 * the index that OSIOCTLREQUEST_INTERRUPT_QUERY and
 * OSIOCTLREQUEST_INTERRUPT_CONTROL accept for it, the same way as the
 * Interrupt descriptors of _CRS. A device with such a connection is only
 * given to its driver once the route of the pin is known.
 *
 * A device of a device tree, on the platform bus or the RP1 bus, answers with
 * the I2C controller that its own node names in "ddc", as an HDMI node does. It
 * has one connection then, and none without the property. Such a connection
 * holds its Kind and the two IDs of the controller only, as the tree says
 * nothing else about it. The driver must know the addresses it talks to.
 *
 * Every other bus answers OS_ENOTSUPPORTED.
 */

#ifndef __DDK_DEVICES_CONNECTIONS_H__
#define __DDK_DEVICES_CONNECTIONS_H__

#include <ddk/ddkdefs.h>
#include <ddk/types/device_ioctl.h>

_CODE_BEGIN

/**
 * @brief Read one connection of a device, or the values of the device only.
 *
 * @param device The device, assigned to this driver.
 * @param index  The connection, from 0 to ConnectionCount - 1, or
 *               DEVICE_CONNECTIONS_DEVICE.
 * @param answer Receives the answer. Unchanged on failure.
 * @return OS_EOK, also for a device without connections when index is
 *         DEVICE_CONNECTIONS_DEVICE.
 *         OS_ENOENT when index is past the last connection.
 *         OS_ENOTSUPPORTED when the device's bus has no connections.
 *         OS_EINVALPARAMS for a NULL answer. The error of the request
 *         otherwise.
 */
DDKDECL(oserr_t,
DeviceConnectionsQuery(
    _In_  uuid_t                           device,
    _In_  uint32_t                         index,
    _Out_ struct DeviceConnectionsRequest* answer));

_CODE_END

#endif //!__DDK_DEVICES_CONNECTIONS_H__
