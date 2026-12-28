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
 * The resources of one ACPI namespace device, read from its _CRS (stage B2
 * of docs/acpi-device-bus-design.md, "Resources"). resources.c decodes the
 * resource template on the AML thread while the walk runs (devices.c), and
 * the result is kept with the device for the lifetime of deviced. The bus
 * (bus/acpi) answers the requests of drivers from it and never runs _CRS
 * again.
 *
 * This header does not include ACPICA, so the bus can read the result
 * without calling ACPICA. Only built in builds with ACPI support.
 */

#ifndef __FIRMWARE_ACPI_RESOURCES_H__
#define __FIRMWARE_ACPI_RESOURCES_H__

#include <ddk/devices/acpi.h>
#include <ddk/devices/connections.h>
#include <ddk/devices/resources.h>
#include <os/osdefs.h>

// The most memory and port ranges kept for one ACPI device. Kept at 8 even
// though DeviceResources now holds 12 for Raspberry Pi HDMI nodes. Further
// ranges are counted as unsupported.
#define ACPI_RESOURCES_MAX_RANGES 8
_Static_assert(ACPI_RESOURCES_MAX_RANGES <= DEVICE_MAX_REGISTERS,
               "ACPI ranges must fit in DeviceResources");

/**
 * What a range of a device describes.
 */
enum AcpiRangeKind {
    // Registers in physical memory (MMIO).
    AcpiRangeMemory,
    // x86 I/O ports.
    AcpiRangePort
};

/**
 * @brief One memory or port range that the device uses (a consumer range).
 * Length is kept as firmware gives it, also when it is not a whole number of
 * pages (0xFFFFF for the USB controllers of the Zenbook). Length is never 0.
 */
struct AcpiRange {
    enum AcpiRangeKind Kind;
    uint64_t           Base;
    uint64_t           Length;
};

/**
 * @brief One interrupt line of the device, from an extended interrupt
 * descriptor or, on x86, a legacy IRQ descriptor.
 * Gsiv is the GSIV (Global System Interrupt Vector) for an extended
 * descriptor and the ISA IRQ for a legacy one. AcpiConform holds the
 * INTERRUPT_ACPICONFORM_* flags the kernel takes for the line: PRESENT and
 * FIXED always, TRIGGERMODE when it is level triggered, POLARITY when it is
 * active low, SHAREABLE when it may be shared and ISA_IRQ when it comes from a
 * legacy descriptor. WakeCapable is 1 when the descriptor says the interrupt can
 * wake the system. It is recorded, not used.
 */
struct AcpiInterrupt {
    uint32_t Gsiv;
    uint32_t AcpiConform;
    uint32_t WakeCapable;
};

/**
 * What a connection descriptor points at (D19). The bus makes a device with
 * an I2C or GpioInt connection wait for that controller (stage N3 of
 * docs/acpi-input-design.md, I6) and answers the connections to its driver.
 */
enum AcpiConnectionKind {
    // GpioInt: a GPIO pin used as an interrupt.
    AcpiConnectionGpioInterrupt,
    // GpioIo: a GPIO pin used as an input or an output.
    AcpiConnectionGpioIo,
    // I2cSerialBusV2: a device on an I2C bus.
    AcpiConnectionI2c,
    // SpiSerialBusV2: a device on an SPI bus.
    AcpiConnectionSpi,
    // UartSerialBusV2: a device on a UART.
    AcpiConnectionUart
};

/**
 * @brief One connection of the device to another device: GPIO pins or a
 * serial bus. Controller is the namespace path of the GPIO or bus controller
 * as the descriptor writes it (its resource source), or empty when the
 * descriptor names none or the path does not fit. ControllerPath is the same
 * object as an absolute path with padded segments (\_SB_.GIO0), the form a
 * published device's Path has, or empty when the descriptor's path names no
 * object. The bus finds the controller's device by it.
 *   GPIO       FirstPin is the first pin of the pin table and PinCount the
 *              number of pins. Flags holds the DEVICE_CONNECTION_GPIO_*
 *              bits of ddk/devices/connections.h and Pull the PinConfig
 *              byte. Address and Speed are 0.
 *   I2C        Address is the device address and Speed the bus speed in Hz.
 *              Flags holds DEVICE_CONNECTION_I2C_10BIT for a 10-bit address.
 *   SPI        Address is the chip select and Speed the bus speed in Hz.
 *   UART       Speed is the baud rate. Address is 0.
 */
struct AcpiConnection {
    enum AcpiConnectionKind Kind;
    uint32_t                FirstPin;
    uint32_t                PinCount;
    uint32_t                Flags;
    uint32_t                Pull;
    uint32_t                Address;
    uint32_t                Speed;
    char                    Controller[ACPI_DEVICE_MAX_PATH];
    char                    ControllerPath[ACPI_DEVICE_MAX_PATH];
};

/**
 * What came of reading the _CRS of a device.
 */
enum AcpiResourcesState {
    // _CRS was not read, because the device is not published (hidden,
    // skipped, a companion and so on). The device has no resources here.
    AcpiResourcesNotRead,
    // The device has no _CRS, so it has no resources.
    AcpiResourcesNoMethod,
    // _CRS ran and its resource template was decoded.
    AcpiResourcesDecoded,
    // _CRS failed (an AML error), did not return a buffer, or there was no
    // memory to keep the result. Failure holds the ACPICA status. The device
    // is published without resources.
    AcpiResourcesFailed,
    // _CRS returned a buffer that is not a valid resource template. Failure
    // holds the ACPICA status. The device is published without resources.
    AcpiResourcesRefused
};

/**
 * @brief The resources of one device, as _CRS describes them.
 * Ranges holds RangeCount memory and port ranges in descriptor order.
 * Interrupts holds InterruptCount lines, one per interrupt number of each
 * kept descriptor, in descriptor order, so an index is stable for the
 * lifetime of the device. Connections holds ConnectionCount connections.
 * Unsupported counts the descriptors that are not kept: producer
 * descriptors, interrupts with a resource source, ranges past
 * ACPI_RESOURCES_MAX_RANGES, ports outside x86, and every other kind of
 * descriptor. Both arrays are allocated, and NULL when their count is 0.
 * Failure is NULL unless State is AcpiResourcesFailed or
 * AcpiResourcesRefused. It points to static text.
 */
struct AcpiResources {
    enum AcpiResourcesState State;
    const char*             Failure;
    uint32_t                RangeCount;
    struct AcpiRange        Ranges[ACPI_RESOURCES_MAX_RANGES];
    uint32_t                InterruptCount;
    struct AcpiInterrupt*   Interrupts;
    uint32_t                ConnectionCount;
    struct AcpiConnection*  Connections;
    uint32_t                Unsupported;
};

/**
 * @brief Runs _CRS of a device and decodes its resource template. Runs on the
 * AML thread only, from the walk (devices.c). _CRS is run once per device.
 *
 * @param handle    The ACPICA handle of the device (ACPI_HANDLE).
 * @param path      The path of the device, for the log.
 * @param resources Receives the result. Must be zero-initialized. State says
 *                  what came of it. Release it with AcpiResourcesDestroy.
 * @return OS_EOK when State was set, also when _CRS is missing, failed or
 *         was refused. OS_EPERMISSIONS when called outside the AML thread,
 *         which is logged.
 */
__EXTERN oserr_t
AcpiResourcesRead(
    _In_  void*                 handle,
    _In_  const char*           path,
    _Out_ struct AcpiResources* resources);

/**
 * @brief Frees the arrays of a result and resets it to AcpiResourcesNotRead.
 *
 * @param resources The result. May be zero-initialized.
 */
__EXTERN void
AcpiResourcesDestroy(
    _InOut_ struct AcpiResources* resources);

#endif //!__FIRMWARE_ACPI_RESOURCES_H__
