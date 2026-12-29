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
 * controller (CLKD), the driver evaluates itself (ddk/devices/acpi-evaluate.h).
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

#ifndef __DDK_CONNECTIONS_H__
#define __DDK_CONNECTIONS_H__

#include <ddk/ddkdefs.h>
#include <ddk/devices/acpi.h>

_CODE_BEGIN

#define DEVICE_CONNECTIONS_VERSION 2

// Index value that asks for the values of the device only. Connection is
// then left zero. A device without connections answers this too.
#define DEVICE_CONNECTIONS_DEVICE UINT32_MAX

// The most interrupt lines whose GSIV the answer holds.
#define DEVICE_CONNECTIONS_MAX_LINES 32

// InterruptIndex of a connection that has no interrupt line.
#define DEVICE_CONNECTION_NO_INTERRUPT UINT32_MAX

/**
 * What a connection points at.
 */
enum DeviceConnectionKind {
    // Nothing: the answer to DEVICE_CONNECTIONS_DEVICE.
    DeviceConnectionNone = 0,
    // GpioInt: a GPIO pin used as an interrupt.
    DeviceConnectionGpioInterrupt,
    // GpioIo: a GPIO pin used as an input or an output.
    DeviceConnectionGpioIo,
    // I2cSerialBusV2: the device sits on an I2C bus. For a device tree
    // device, the I2C controller that its node names in "ddc".
    DeviceConnectionI2c,
    // SpiSerialBusV2: the device sits on an SPI bus.
    DeviceConnectionSpi,
    // UartSerialBusV2: the device sits on a UART.
    DeviceConnectionUart
};

// Flags of a GPIO connection, from the descriptor. Without LEVEL the pin
// is edge triggered, without ACTIVE_LOW or ACTIVE_BOTH it is active high.
#define DEVICE_CONNECTION_GPIO_LEVEL       0x01U
#define DEVICE_CONNECTION_GPIO_ACTIVE_LOW  0x02U
#define DEVICE_CONNECTION_GPIO_ACTIVE_BOTH 0x04U
#define DEVICE_CONNECTION_GPIO_SHARED      0x08U
#define DEVICE_CONNECTION_GPIO_WAKE        0x10U
// Flag of an I2C connection: the address has 10 bits, not 7.
#define DEVICE_CONNECTION_I2C_10BIT        0x20U

// Pull of a GPIO connection, the PinConfig byte of the descriptor (ACPI
// 6.5, 6.4.3.8.1). Values from 0x80 on are vendor values and passed as they
// are.
#define DEVICE_CONNECTION_PULL_DEFAULT 0U
#define DEVICE_CONNECTION_PULL_UP      1U
#define DEVICE_CONNECTION_PULL_DOWN    2U
#define DEVICE_CONNECTION_PULL_NONE    3U

/**
 * @brief One connection of the device, in _CRS order for an ACPI device.
 *   GPIO   FirstPin and PinCount are the pin table, Flags the trigger,
 *          polarity, sharing and wake of the descriptor, Pull its PinConfig.
 *   I2C    Address is the bus address and Speed the bus speed in Hz.
 *          DEVICE_CONNECTION_I2C_10BIT in Flags for a 10-bit address.
 *   SPI    Address is the chip select and Speed the bus speed in Hz.
 *   UART   Speed is the baud rate.
 * Controller is the namespace path of the controller with padded segments
 * (\_SB_.IC20), the same path the controller's own AcpiDevice_t has. It is
 * empty when the path in the descriptor names no object.
 * ControllerId and ControllerDriver are the controller's device and the
 * endpoint of its driver, once that driver has enabled the controller for
 * the connection's kind (DEVICE_CONTROLLER_GPIO or DEVICE_CONTROLLER_I2C in
 * ddk/devices/controller.h). UUID_INVALID before that, and again once the
 * process of that driver has ended.
 * InterruptIndex is set for a GpioInt connection whose pin has a line of
 * its own, and DEVICE_CONNECTION_NO_INTERRUPT otherwise.
 *
 * The connection of a device tree device has Kind DeviceConnectionI2c, the two
 * IDs and InterruptIndex DEVICE_CONNECTION_NO_INTERRUPT. Address, Speed and
 * every other number are zero, and Controller is empty.
 */
struct DeviceConnection {
    uint32_t Kind;
    uint32_t Flags;
    uint32_t FirstPin;
    uint32_t PinCount;
    uint32_t Pull;
    uint32_t Address;
    uint32_t Speed;
    uint32_t InterruptIndex;
    uuid_t   ControllerId;
    uuid_t   ControllerDriver;
    char     Controller[ACPI_DEVICE_MAX_PATH];
};

/**
 * @brief Wire format of OSIOCTLREQUEST_DEVICE_CONNECTIONS.
 * The driver sets Version to DEVICE_CONNECTIONS_VERSION, Index to the
 * connection it wants or to DEVICE_CONNECTIONS_DEVICE, and every other field
 * to zero. The bus fills the rest:
 *   ConnectionCount       the number of connections of the device
 *   InterruptCount        the interrupt lines of the Interrupt descriptors
 *                         of _CRS, indexes 0 to InterruptCount - 1
 *   Gsivs                 the GSIV of each Interrupt descriptor line of _CRS,
 *                         the first DEVICE_CONNECTIONS_MAX_LINES of them. A
 *                         GPIO controller's driver uses them to tell which
 *                         line one of its resources is. Nothing is read
 *                         from the hardware for them.
 *   Connection            connection Index, zero for DEVICE_CONNECTIONS_DEVICE
 * InterruptCount and Gsivs are zero for a device tree device.
 */
struct DeviceConnectionsRequest {
    uint32_t                Version;
    uint32_t                Index;
    uint32_t                ConnectionCount;
    uint32_t                InterruptCount;
    uint32_t                Gsivs[DEVICE_CONNECTIONS_MAX_LINES];
    struct DeviceConnection Connection;
};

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

#endif //!__DDK_CONNECTIONS_H__
