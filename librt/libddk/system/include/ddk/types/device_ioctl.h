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
 * Wire layouts for OSDeviceIOCtl requests shared between libddk and deviced.
 * When any layout here changes, rebuild deviced and every driver together.
 */

#ifndef __DDK_TYPES_DEVICE_IOCTL_H__
#define __DDK_TYPES_DEVICE_IOCTL_H__

#include <ddk/ddkdefs.h>
#include <ddk/devices/acpi.h>
#include <os/types/deviceio.h>

_CODE_BEGIN

// ---------------------------------------------------------------------------
// OSIOCTLREQUEST_DEVICE_RESOURCES
// ---------------------------------------------------------------------------

#define DEVICE_MAX_REGISTERS 12

/**
 * @brief Identifies the PCI device that a device sits directly below, as
 * reported by the bus of the device. A VendorId of zero means there is no such
 * parent, or the bus does not know it. The values describe the parent only.
 * They say nothing about the device itself.
 */
typedef struct DeviceParentPciIdentity {
    uint32_t VendorId;
    uint32_t ProductId;
    uint32_t Revision;
} DeviceParentPciIdentity_t;

/**
 * @brief The register ranges of a device and the identity of its PCI parent.
 * Count gives the number of valid entries in Registers. ParentPci is all zero
 * when the bus cannot name a PCI parent.
 */
typedef struct DeviceResources {
    uint32_t                  Count;
    DeviceIo_t                Registers[DEVICE_MAX_REGISTERS];
    DeviceParentPciIdentity_t ParentPci;
} DeviceResources_t;

// ---------------------------------------------------------------------------
// OSIOCTLREQUEST_CONTROLLER_ENABLE / OSIOCTLREQUEST_CONTROLLER_DISABLE
// ---------------------------------------------------------------------------

// Controller kind flags carried in DeviceControllerRequest.Kinds.
#define DEVICE_CONTROLLER_GPIO         0x1U
#define DEVICE_CONTROLLER_CLOCK        0x2U
#define DEVICE_CONTROLLER_FIRMWARE     0x4U
#define DEVICE_CONTROLLER_I2C          0x8U
#define DEVICE_CONTROLLER_PINS         0x10U
#define DEVICE_CONTROLLER_RESET        0x20U
#define DEVICE_CONTROLLER_POWER_DOMAIN 0x40U

/**
 * @brief Wire format of OSIOCTLREQUEST_CONTROLLER_ENABLE and
 * OSIOCTLREQUEST_CONTROLLER_DISABLE.
 */
typedef struct DeviceControllerRequest {
    uint32_t Kinds;
} DeviceControllerRequest_t;

// ---------------------------------------------------------------------------
// OSIOCTLREQUEST_CLOCK_RATE / OSIOCTLREQUEST_CLOCK_MIN_RATE
// ---------------------------------------------------------------------------

/**
 * @brief Wire format of OSIOCTLREQUEST_CLOCK_RATE and
 * OSIOCTLREQUEST_CLOCK_MIN_RATE.
 * Index selects the clock by its position in the device's "clocks" property,
 * starting at zero. Reserved must be zero. In a rate read Rate must be zero
 * in the request. In a minimum rate request Rate holds the asked rate in Hz
 * and must not be zero. deviced writes the rate the clock has, in Hz, to Rate.
 */
typedef struct DeviceClockRequest {
    uint32_t Index;
    uint32_t Reserved;
    uint64_t Rate;
} DeviceClockRequest_t;

// ---------------------------------------------------------------------------
// OSIOCTLREQUEST_SUPPLY_CONTROL
// ---------------------------------------------------------------------------

// Size of the name field of a supply request, including the terminating zero.
// A name can be at most 31 characters long.
#define DEVICE_SUPPLY_NAME_MAX 32

// Operations of OSIOCTLREQUEST_SUPPLY_CONTROL.
enum DeviceSupplyOperation {
    // The driver runs this supply itself. Value must be zero.
    DeviceSupplyOperationManage = 1,
    // Switch the supply on (Value 1) or off (Value 0).
    DeviceSupplyOperationSetState,
    // Read the present voltage. deviced writes it to Value in microvolts.
    DeviceSupplyOperationGetVoltage,
    // Select the voltage in Value, in microvolts.
    DeviceSupplyOperationSetVoltage
};

/**
 * @brief Wire format of OSIOCTLREQUEST_SUPPLY_CONTROL.
 * Operation is a DeviceSupplyOperation. Value is the argument or the answer,
 * as the operation describes. Name is the supply name, zero terminated, and
 * every byte after the terminator must be zero. deviced writes the answer back
 * into the same structure.
 */
typedef struct DeviceSupplyRequest {
    uint32_t Operation;
    uint32_t Value;
    char     Name[DEVICE_SUPPLY_NAME_MAX];
} DeviceSupplyRequest_t;

// ---------------------------------------------------------------------------
// OSIOCTLREQUEST_GPIO_LINE
// ---------------------------------------------------------------------------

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
 */
typedef struct DeviceGpioLineRequest {
    uint32_t Version;
    uint32_t Depth;
    uint32_t NodeIndex;
    uint32_t Entry;
    uint32_t Operation;
    uint32_t Level;
    char     Property[DEVICE_GPIO_LINE_PROPERTY_SIZE];
} DeviceGpioLineRequest_t;

// ---------------------------------------------------------------------------
// OSIOCTLREQUEST_FIRMWARE_NODE
// ---------------------------------------------------------------------------

// Layout version of a single-node description.
#define DEVICE_FIRMWARE_NODE_VERSION    1U
// Description bytes one request carries.
#define DEVICE_FIRMWARE_NODE_CHUNK_SIZE 1024U
// Largest description deviced hands out and a driver accepts.
#define DEVICE_FIRMWARE_NODE_MAX_LENGTH 32768U

// Child record flags.
#define DEVICE_FIRMWARE_CHILD_ENABLED 0x1U // the child's "status" allows use
#define DEVICE_FIRMWARE_CHILD_HAS_REG 0x2U // the child has a "reg" property

// Layout version of a description with the nodes below the device's node.
#define DEVICE_FIRMWARE_TREE_VERSION    2U
// Most levels below the device's own node that a description can hold.
#define DEVICE_FIRMWARE_NODE_MAX_DEPTH  3U
// Parent of the device's own node, the first node of a version 2 description.
#define DEVICE_FIRMWARE_NODE_NO_PARENT  0xFFFFFFFFU

// Node record flags of a version 2 description.
#define DEVICE_FIRMWARE_NODE_ENABLED    0x1U // the node and every node above it allow use ("status")
#define DEVICE_FIRMWARE_NODE_HAS_REG    0x2U // the node has a "reg" property

/**
 * @brief Wire format of OSIOCTLREQUEST_FIRMWARE_NODE.
 */
typedef struct DeviceFirmwareNodeRequest {
    uint32_t Offset;
    uint32_t Depth;
    uint32_t Length;
    uint32_t Count;
    uint8_t  Data[DEVICE_FIRMWARE_NODE_CHUNK_SIZE];
} DeviceFirmwareNodeRequest_t;

/**
 * @brief First bytes of a version 1 firmware node description.
 */
typedef struct DeviceFirmwareNodeHeader {
    uint32_t Version;
    uint32_t Length;
    uint32_t ParentAddressCells;
    uint32_t ParentSizeCells;
    uint32_t PropertyCount;
    uint32_t ChildCount;
} DeviceFirmwareNodeHeader_t;

/**
 * @brief First bytes of a version 2 firmware tree description.
 */
typedef struct DeviceFirmwareTreeHeader {
    uint32_t Version;
    uint32_t Length;
    uint32_t Depth;
    uint32_t NodeCount;
} DeviceFirmwareTreeHeader_t;

/**
 * @brief Header that starts each node record of a version 2 description.
 */
typedef struct DeviceFirmwareTreeNodeHeader {
    uint32_t Parent;
    uint32_t Depth;
    uint32_t Flags;
    uint32_t NameLength;
    uint32_t Length;
} DeviceFirmwareTreeNodeHeader_t;

// ---------------------------------------------------------------------------
// OSIOCTLREQUEST_DEVICE_CONNECTIONS
// ---------------------------------------------------------------------------

#define DEVICE_CONNECTIONS_VERSION 2
#define DEVICE_CONNECTIONS_DEVICE  UINT32_MAX
#define DEVICE_CONNECTIONS_MAX_LINES 32
#define DEVICE_CONNECTION_NO_INTERRUPT UINT32_MAX

/**
 * What a connection points at.
 */
enum DeviceConnectionKind {
    DeviceConnectionNone = 0,
    DeviceConnectionGpioInterrupt,
    DeviceConnectionGpioIo,
    DeviceConnectionI2c,
    DeviceConnectionSpi,
    DeviceConnectionUart
};

#define DEVICE_CONNECTION_GPIO_LEVEL       0x01U
#define DEVICE_CONNECTION_GPIO_ACTIVE_LOW  0x02U
#define DEVICE_CONNECTION_GPIO_ACTIVE_BOTH 0x04U
#define DEVICE_CONNECTION_GPIO_SHARED      0x08U
#define DEVICE_CONNECTION_GPIO_WAKE        0x10U
#define DEVICE_CONNECTION_I2C_10BIT        0x20U

#define DEVICE_CONNECTION_PULL_DEFAULT 0U
#define DEVICE_CONNECTION_PULL_UP      1U
#define DEVICE_CONNECTION_PULL_DOWN    2U
#define DEVICE_CONNECTION_PULL_NONE    3U

/**
 * @brief One connection of the device, in _CRS order for an ACPI device.
 */
typedef struct DeviceConnection {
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
} DeviceConnection_t;

/**
 * @brief Wire format of OSIOCTLREQUEST_DEVICE_CONNECTIONS.
 */
typedef struct DeviceConnectionsRequest {
    uint32_t           Version;
    uint32_t           Index;
    uint32_t           ConnectionCount;
    uint32_t           InterruptCount;
    uint32_t           Gsivs[DEVICE_CONNECTIONS_MAX_LINES];
    DeviceConnection_t Connection;
} DeviceConnectionsRequest_t;

// ---------------------------------------------------------------------------
// OSIOCTLREQUEST_ACPI_EVALUATE
// ---------------------------------------------------------------------------

#define DEVICE_ACPI_EVALUATE_VERSION   1U
#define DEVICE_ACPI_EVALUATE_DATA_SIZE 1024U
#define DEVICE_ACPI_NAME_LENGTH        4U
#define DEVICE_ACPI_MAX_ARGUMENTS      4U
#define DEVICE_ACPI_MAX_STRING         255U
#define DEVICE_ACPI_MAX_BUFFER         256U
#define DEVICE_ACPI_MAX_ELEMENTS       64U
#define DEVICE_ACPI_MAX_DEPTH          2U

#define DEVICE_ACPI_VALUE_INTEGER 1U
#define DEVICE_ACPI_VALUE_STRING  2U
#define DEVICE_ACPI_VALUE_BUFFER  3U
#define DEVICE_ACPI_VALUE_PACKAGE 4U

/**
 * @brief Wire format of OSIOCTLREQUEST_ACPI_EVALUATE.
 */
typedef struct DeviceAcpiEvaluateRequest {
    uint32_t Version;
    char     Name[DEVICE_ACPI_NAME_LENGTH];
    uint32_t Count;
    uint32_t Length;
    uint8_t  Data[DEVICE_ACPI_EVALUATE_DATA_SIZE];
} DeviceAcpiEvaluateRequest_t;

/**
 * @brief First eight bytes of each packed item in Data.
 */
typedef struct DeviceAcpiValueHeader {
    uint32_t Type;
    uint32_t Length;
} DeviceAcpiValueHeader_t;

_CODE_END
#endif //!__DDK_TYPES_DEVICE_IOCTL_H__
