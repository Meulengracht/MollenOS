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
 * GPIO lines that a driver sets or reads itself.
 *
 * A device tree node can name GPIO lines of a GPIO controller in a "gpios"
 * property or in a property whose name ends in "-gpios", such as
 * "reset-gpios" of an Ethernet PHY. The driver of the device may make such a
 * line an output, set its level and read it, for a line that the device's
 * own node or a node below it names, down to DEVICE_FIRMWARE_NODE_MAX_DEPTH
 * levels (ddk/devices/firmware-node.h). deviced sends the request to the
 * driver of the GPIO controller, so the driver of the device writes no
 * register of the controller.
 *
 * A line is named the way the firmware node description names it:
 *   Depth      the depth of the description the node was found in, 0 for a
 *              description of the device's node alone (DeviceFirmwareNodeRead)
 *   NodeIndex  the index of the node in that description, which is
 *              DeviceFirmwareTreeNode_t.Index, and 0 for the device's node
 *   Property   the name of the property, at most 31 characters
 *   Entry      the position of the line in the property, starting at 0
 *
 * Levels are DEVICE_GPIO_LINE_ASSERTED and DEVICE_GPIO_LINE_RELEASED. deviced
 * reads the active-low flag of the line from the property and applies it, so
 * the driver never deals with the polarity of the wiring.
 *
 * The device must be prepared by the caller (DevicePrepare). The device waits
 * before its driver starts until the controllers of its lines work, and it
 * stays a user of them while it is prepared. The driver does its own timing
 * between requests. A line keeps its last level after the device stops.
 *
 * A line that a regulator of deviced drives (the enable line of
 * "regulator-fixed", the lines of "regulator-gpio") is refused, as is a line
 * whose controller is the device itself or a node below it.
 */

#ifndef __DDK_GPIO_LINE_H__
#define __DDK_GPIO_LINE_H__

#include <ddk/ddkdefs.h>

_CODE_BEGIN

// Layout version of struct DeviceGpioLineRequest.
#define DEVICE_GPIO_LINE_VERSION       1U

// Room for the property name, its terminating zero included.
#define DEVICE_GPIO_LINE_PROPERTY_SIZE 32U

// Levels of a line, with the active-low flag of the line applied.
#define DEVICE_GPIO_LINE_RELEASED 0U
#define DEVICE_GPIO_LINE_ASSERTED 1U

/**
 * @brief What a GPIO line request does.
 */
enum DeviceGpioLineOperation {
    // Make the line an output, driven to Level as it becomes one.
    DeviceGpioLineOutput = 1,
    // Drive an output line to Level.
    DeviceGpioLineSetLevel,
    // Read the present level of the line into Level.
    DeviceGpioLineGetLevel
};

/**
 * @brief Wire format of OSIOCTLREQUEST_GPIO_LINE.
 * Version is DEVICE_GPIO_LINE_VERSION. Depth, NodeIndex, Entry and Property
 * name the line as described at the top of this file. Property is a string
 * with its terminating zero inside the array. Operation is a
 * DeviceGpioLineOperation. Level is the level to drive, or zero for a read,
 * which deviced answers in Level.
 */
struct DeviceGpioLineRequest {
    uint32_t Version;
    uint32_t Depth;
    uint32_t NodeIndex;
    uint32_t Entry;
    uint32_t Operation;
    uint32_t Level;
    char     Property[DEVICE_GPIO_LINE_PROPERTY_SIZE];
};

/**
 * @brief One GPIO line of a device, named as described at the top of this
 * file. Property must stay valid while the line is used.
 */
typedef struct DeviceGpioLine {
    uuid_t      Device;
    uint32_t    Depth;
    uint32_t    NodeIndex;
    const char* Property;
    uint32_t    Entry;
} DeviceGpioLine_t;

// The return values of the three functions below:
// OS_EOK on success.
// OS_EINVALPARAMS for a missing pointer, a level other than the two levels,
// a depth above DEVICE_FIRMWARE_NODE_MAX_DEPTH, a property name that is too
// long or names no GPIO lines, or a node whose property cannot be decoded.
// OS_EBUSY or OS_EPERMISSIONS when the caller has not prepared the device,
// and OS_EBUSY while its bus shuts down.
// OS_ENOENT when the node, the property or the entry does not exist, or the
// node is disabled.
// OS_EPERMISSIONS when the line is not the device's to set: a regulator
// drives it, or its controller is the device or a node below it.
// OS_ENOTCONNECTED when the controller of the line has ended, OS_ETIMEOUT
// when its driver did not answer in time, OS_EDEVFAULT when its driver
// failed the request.
// OS_ENOTSUPPORTED when the bus of the device has no GPIO lines, as the ACPI
// device bus.

/**
 * @brief Make a line an output, driven to level as it becomes one, so it
 * never shows the other level in between.
 *
 * @param line The line.
 * @param level DEVICE_GPIO_LINE_ASSERTED or DEVICE_GPIO_LINE_RELEASED.
 */
DDKDECL(oserr_t,
DeviceGpioLineSetOutput(
    _In_ const DeviceGpioLine_t* line,
    _In_ uint32_t                level));

/**
 * @brief Drive an output line to a level.
 *
 * @param line The line, made an output with DeviceGpioLineSetOutput.
 * @param level DEVICE_GPIO_LINE_ASSERTED or DEVICE_GPIO_LINE_RELEASED.
 */
DDKDECL(oserr_t,
DeviceGpioLineSet(
    _In_ const DeviceGpioLine_t* line,
    _In_ uint32_t                level));

/**
 * @brief Read the present level of a line.
 *
 * @param line The line.
 * @param level Receives DEVICE_GPIO_LINE_ASSERTED or DEVICE_GPIO_LINE_RELEASED.
 *              Unchanged on failure.
 */
DDKDECL(oserr_t,
DeviceGpioLineGet(
    _In_  const DeviceGpioLine_t* line,
    _Out_ uint32_t*               level));

_CODE_END

#endif //!__DDK_GPIO_LINE_H__
