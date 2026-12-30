/**
 * Copyright 2023, Philip Meulengracht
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
 */

#ifndef __OS_TYPES_DEVICE_H__
#define	__OS_TYPES_DEVICE_H__

#include <os/types/memory.h>

#define __IOCTL_IN 0x10000

enum OSIOCtlRequest {
    OSIOCTLREQUEST_BUS_CONTROL         = 0,
    OSIOCTLREQUEST_PCI_INTERRUPT_QUERY = 1 | __IOCTL_IN,
    OSIOCTLREQUEST_PCI_INTERRUPT       = 2,
    // Reserves, enables, disables or releases one platform interrupt source.
    // The argument is a DeviceInterruptSourceRequest.
    OSIOCTLREQUEST_INTERRUPT_CONTROL   = 3,
    // Reads the details of one interrupt source. The source is picked by its index
    // in the firmware tables. The argument is a DeviceInterruptSourceQuery.
    OSIOCTLREQUEST_INTERRUPT_QUERY     = 4 | __IOCTL_IN,
    // Returns the list of IO resources registered for the device, such as register
    // ranges. Nothing is mapped into the driver by this request.
    OSIOCTLREQUEST_DEVICE_RESOURCES    = 5 | __IOCTL_IN,
    // Moves the device to a new stage. The argument is the stage value (prepare,
    // start or stop). Prepare only turns on register access. Start also lets the
    // device do DMA, and stop turns DMA off again.
    OSIOCTLREQUEST_DEVICE_SET_STAGE    = 6,
    // Lets the device work as a GPIO and or clock controller for other devices,
    // or as the way to the platform firmware. deviced may then send its driver
    // GPIO, clock and firmware requests. The device must be prepared first. The argument is a DeviceControllerRequest
    // from ddk/devices/controller.h.
    OSIOCTLREQUEST_CONTROLLER_ENABLE   = 7,
    // Stops the device from working as a GPIO and or clock controller, or as
    // the way to the platform firmware. The argument is a DeviceControllerRequest from ddk/devices/controller.h.
    OSIOCTLREQUEST_CONTROLLER_DISABLE  = 8,
    // Runs one supply operation for a named supply of the device: opt out of
    // the default switch-on, switch it, or read or set its voltage. The
    // argument is a DeviceSupplyRequest from ddk/devices/supply.h, and the answer is
    // written back into it.
    OSIOCTLREQUEST_SUPPLY_CONTROL      = 9 | __IOCTL_IN,
    // Reads the rate of one clock of a prepared device. The argument is a
    // DeviceClockRequest from ddk/devices/clock.h, and the rate is written back into it.
    OSIOCTLREQUEST_CLOCK_RATE          = 10 | __IOCTL_IN,
    // Returns one chunk of the firmware description of the device's own node:
    // its properties and its direct children, and with a depth of 1 to 3 also
    // the nodes below it down to that many levels. Does not touch the
    // hardware, so it works before the device is prepared. The argument is a
    // DeviceFirmwareNodeRequest from ddk/devices/firmware_node.h.
    OSIOCTLREQUEST_FIRMWARE_NODE       = 11 | __IOCTL_IN,
    // Resets a prepared device: its bus releases the reset lines the device
    // holds and takes them again. Clocks, power, DMA and interrupts stay. The
    // argument must be one uint32_t set to zero.
    OSIOCTLREQUEST_DEVICE_RESET        = 12,
    // Makes one clock of a prepared device run at a rate or faster, and
    // never slower. The argument is a DeviceClockRequest from
    // ddk/devices/clock.h with the asked rate, and the rate the clock has
    // afterwards is written back into it.
    OSIOCTLREQUEST_CLOCK_MIN_RATE      = 13 | __IOCTL_IN,
    // Tells the platform firmware to stop driving the display. Only the
    // driver of a prepared display scaler may ask. The argument must be one
    // uint32_t set to zero. See ddk/devices/display_firmware.h.
    OSIOCTLREQUEST_DISPLAY_STOP_FIRMWARE = 14,
    // Returns one connection of a device to a controller. For an ACPI device
    // that is a GPIO or serial bus controller from its _CRS, with the counts
    // and GSIVs of the device's interrupt lines. For a device of a device
    // tree it is the I2C controller that its node names in "ddc". The
    // argument is a DeviceConnectionsRequest from ddk/devices/connections.h,
    // and the answer is written back into it.
    OSIOCTLREQUEST_DEVICE_CONNECTIONS  = 15 | __IOCTL_IN,
    // Evaluates one object of the driver's own ACPI device: _DSM, or a name
    // that does not start with an underscore, found directly below the
    // device in the namespace. The argument is a DeviceAcpiEvaluateRequest
    // from ddk/devices/acpi_evaluate.h with the name and the arguments, and
    // the result is written back into it. The ACPI device of a PCI function is
    // the one whose _ADR names it.
    OSIOCTLREQUEST_ACPI_EVALUATE       = 16 | __IOCTL_IN,
    // Makes a GPIO line an output, sets its level or reads it, for a line
    // that the device's own node or a node below it names. The device must
    // be prepared. The argument is a DeviceGpioLineRequest from
    // ddk/devices/gpio_line.h, and the level of a read is written back into
    // it.
    OSIOCTLREQUEST_GPIO_LINE           = 17 | __IOCTL_IN
};

/**
 * @brief Bus control flags for a device.
 */
struct OSIOCtlBusControl {
    unsigned int Flags;
};

#endif //!__OS_TYPES_DEVICE_H__
