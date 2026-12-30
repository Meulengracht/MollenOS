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
 * Decodes the _CRS of a namespace device (stage B2 of
 * docs/acpi-device-bus-design.md, "Resources"). Runs on the AML thread,
 * called by the walk in devices.c. See resources.h for the result.
 *
 * The steps, in this order:
 *   1. _CRS is run once. A failing method, or one that does not return a
 *      buffer, makes the result AcpiResourcesFailed.
 *   2. The buffer must hold a resource template with an end tag. ACPICA
 *      converts it into a list of ACPI_RESOURCE entries. A buffer that is not
 *      a valid template makes the result AcpiResourcesRefused.
 *   3. Each descriptor is kept or counted as unsupported:
 *        memory     fixed 32-bit, 24-bit, 32-bit, and Word, DWord, QWord and
 *                   Extended address descriptors of memory type that the
 *                   device uses (consumers). At most ACPI_RESOURCES_MAX_RANGES
 *                   ranges, memory and ports together.
 *        ports      IO, FixedIO and address descriptors of I/O type, on x86.
 *        interrupts extended interrupt descriptors that the device uses and
 *                   that name no other interrupt controller (no resource
 *                   source), and legacy IRQ descriptors on x86.
 *        connections GpioInt, GpioIo and I2C, SPI and UART serial buses,
 *                   with the trigger, polarity, pull and addressing mode.
 *        unsupported everything else, producer descriptors included.
 *      A descriptor with a length or interrupt count of 0 describes nothing
 *      and is passed by.
 *   4. The controller path of each connection is resolved to the padded
 *      absolute path of its object, so the bus can find the controller.
 */

#include <firmware/acpi/acpica.h>
#include <firmware/acpi/namespace.h>
#include <firmware/acpi/resources.h>
#include <os/syslog.h>
#include <os/types/interrupt.h>
#include <stdlib.h>
#include <string.h>

// The interrupt and connection arrays start with room for this many entries
// and double when full.
#define __INITIAL_ENTRIES 4

// The first byte of a small resource descriptor holds its type in bits 6:3
// and its length in bits 2:0. Bit 7 set means a large descriptor, whose
// length is the 16-bit value after the first byte (ACPI 6.5, 6.4.2 and
// 6.4.3). The end tag is the small descriptor of type 0xF, two bytes long.
#define __AML_LARGE_DESCRIPTOR  0x80U
#define __AML_SMALL_TYPE(byte)  (((byte) >> 3) & 0x0FU)
#define __AML_SMALL_LENGTH(byte) ((byte) & 0x07U)
#define __AML_END_TAG_TYPE      0x0FU
#define __AML_LARGE_HEADER      3U

/******************************************************************************
 * Growing the arrays.
 *****************************************************************************/

// Makes room for one more element in an array that doubles when full.
// Returns OS_EOOM when it can't grow, and leaves the array as it was then.
static oserr_t
__Reserve(
    _InOut_ void**    array,
    _In_    uint32_t  count,
    _InOut_ uint32_t* capacity,
    _In_    size_t    elementSize)
{
    uint32_t grown;
    void*    memory;

    if (count < *capacity) {
        return OS_EOK;
    }

    grown = *capacity == 0 ? __INITIAL_ENTRIES : *capacity * 2;
    if (grown <= *capacity || (size_t)grown > SIZE_MAX / elementSize) {
        return OS_EOOM;
    }

    memory = realloc(*array, (size_t)grown * elementSize);
    if (memory == NULL) {
        return OS_EOOM;
    }
    *array = memory;
    *capacity = grown;
    return OS_EOK;
}

/**
 * The state of one decode. The capacities of the two arrays are only needed
 * while the decode runs.
 */
struct __Decode {
    struct AcpiResources* Resources;
    ACPI_HANDLE           Handle;
    const char*           Path;
    uint32_t              InterruptCapacity;
    uint32_t              ConnectionCapacity;
    // Ranges past ACPI_RESOURCES_MAX_RANGES, for one log line at the end.
    uint32_t              RangesLeftOut;
    // OS_EOK, or OS_EOOM once an array could not grow. The decode stops.
    oserr_t               Status;
};

/******************************************************************************
 * The descriptors.
 *****************************************************************************/

// Keeps one memory or port range. A range of length 0 describes nothing.
static void
__AddRange(
    _InOut_ struct __Decode*   decode,
    _In_    enum AcpiRangeKind kind,
    _In_    uint64_t           base,
    _In_    uint64_t           length)
{
    struct AcpiResources* resources = decode->Resources;
    struct AcpiRange*     range;

    if (length == 0) {
        return;
    }

    // The range must not run past the end of the address space.
    if (length - 1 > UINT64_MAX - base) {
        NOTICE("acpi: %s has a range at 0x%llx of 0x%llx bytes that wraps, it is not kept",
               decode->Path, (unsigned long long)base, (unsigned long long)length);
        resources->Unsupported++;
        return;
    }

    if (resources->RangeCount == ACPI_RESOURCES_MAX_RANGES) {
        decode->RangesLeftOut++;
        resources->Unsupported++;
        return;
    }

    range = &resources->Ranges[resources->RangeCount++];
    range->Kind = kind;
    range->Base = base;
    range->Length = length;
}

// Ports only exist on x86. Elsewhere a port descriptor is unsupported.
static void
__AddPorts(
    _InOut_ struct __Decode* decode,
    _In_    uint64_t         base,
    _In_    uint64_t         length)
{
#if defined(__i386__) || defined(__amd64__)
    __AddRange(decode, AcpiRangePort, base, length);
#else
    _CRT_UNUSED(base);
    _CRT_UNUSED(length);
    decode->Resources->Unsupported++;
#endif
}

// Turns the trigger, polarity and sharing of a descriptor into
// INTERRUPT_ACPICONFORM_* flags. Every line from firmware is present and
// fixed to the device.
static uint32_t
__ConformFlags(
    _In_ uint8_t triggering,
    _In_ uint8_t polarity,
    _In_ uint8_t shareable)
{
    uint32_t flags = INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_FIXED;

    if (triggering == ACPI_LEVEL_SENSITIVE) {
        flags |= INTERRUPT_ACPICONFORM_TRIGGERMODE;
    }
    if (polarity == ACPI_ACTIVE_LOW) {
        flags |= INTERRUPT_ACPICONFORM_POLARITY;
    }
    if (shareable == ACPI_SHARED) {
        flags |= INTERRUPT_ACPICONFORM_SHAREABLE;
    }
    return flags;
}

// Keeps the interrupt numbers of one descriptor, each as its own line.
static void
__AddInterrupts(
    _InOut_ struct __Decode* decode,
    _In_    const void*      numbers,
    _In_    size_t           numberSize,
    _In_    uint8_t          count,
    _In_    uint32_t         acpiConform,
    _In_    uint8_t          wakeCapable)
{
    struct AcpiResources* resources = decode->Resources;
    struct AcpiInterrupt* interrupt;
    uint32_t              number;

    for (uint8_t i = 0; i < count; i++) {
        if (__Reserve((void**)&resources->Interrupts, resources->InterruptCount, &decode->InterruptCapacity,
                      sizeof(struct AcpiInterrupt)) != OS_EOK) {
            decode->Status = OS_EOOM;
            return;
        }

        // Legacy IRQ descriptors hold 8-bit numbers, extended ones 32-bit.
        if (numberSize == sizeof(uint8_t)) {
            number = ((const uint8_t*)numbers)[i];
        } else {
            memcpy(&number, (const uint8_t*)numbers + (size_t)i * sizeof(uint32_t), sizeof(uint32_t));
        }

        interrupt = &resources->Interrupts[resources->InterruptCount++];
        interrupt->Gsiv = number;
        interrupt->AcpiConform = acpiConform;
        interrupt->WakeCapable = wakeCapable == ACPI_WAKE_CAPABLE ? 1 : 0;
    }
}

// An extended interrupt descriptor. One that names another interrupt
// controller (a resource source) or that the device produces is not kept,
// and neither is one with the polarity "active both", which only GPIO
// interrupts can have.
static void
__AddExtendedInterrupts(
    _InOut_ struct __Decode*                  decode,
    _In_    const ACPI_RESOURCE_EXTENDED_IRQ* descriptor)
{
    if (descriptor->ProducerConsumer != ACPI_CONSUMER || descriptor->ResourceSource.StringLength != 0 ||
        descriptor->Polarity == ACPI_ACTIVE_BOTH) {
        decode->Resources->Unsupported++;
        return;
    }

    __AddInterrupts(
        decode,
        descriptor->Interrupts,
        sizeof(uint32_t),
        descriptor->InterruptCount,
        __ConformFlags(descriptor->Triggering, descriptor->Polarity, descriptor->Shareable),
        descriptor->WakeCapable
    );
}

// A legacy IRQ descriptor names ISA IRQs, which only exist on x86. The line is
// marked with INTERRUPT_ACPICONFORM_ISA_IRQ, as the kernel does not always use the
// trigger and polarity of such a descriptor. They are passed on as firmware gives
// them.
static void
__AddLegacyInterrupts(
    _InOut_ struct __Decode*         decode,
    _In_    const ACPI_RESOURCE_IRQ* descriptor)
{
#if defined(__i386__) || defined(__amd64__)
    if (descriptor->Polarity == ACPI_ACTIVE_BOTH) {
        decode->Resources->Unsupported++;
        return;
    }

    __AddInterrupts(
        decode,
        descriptor->Interrupts,
        sizeof(uint8_t),
        descriptor->InterruptCount,
        __ConformFlags(descriptor->Triggering, descriptor->Polarity, descriptor->Shareable) |
            INTERRUPT_ACPICONFORM_ISA_IRQ,
        descriptor->WakeCapable
    );
#else
    _CRT_UNUSED(descriptor);
    decode->Resources->Unsupported++;
#endif
}

// Keeps one connection. The controller path is copied with its length, and
// left empty when the descriptor names none or it does not fit.
static struct AcpiConnection*
__AddConnection(
    _InOut_ struct __Decode*            decode,
    _In_    enum AcpiConnectionKind     kind,
    _In_    const ACPI_RESOURCE_SOURCE* source)
{
    struct AcpiResources*  resources = decode->Resources;
    struct AcpiConnection* connection;
    size_t                 length = 0;

    if (__Reserve((void**)&resources->Connections, resources->ConnectionCount, &decode->ConnectionCapacity,
                  sizeof(struct AcpiConnection)) != OS_EOK) {
        decode->Status = OS_EOOM;
        return NULL;
    }

    connection = &resources->Connections[resources->ConnectionCount++];
    memset(connection, 0, sizeof(struct AcpiConnection));
    connection->Kind = kind;

    if (source->StringPtr != NULL && source->StringLength != 0) {
        length = strnlen(source->StringPtr, source->StringLength);
    }
    if (length >= sizeof(connection->Controller)) {
        NOTICE("acpi: %s names a controller of %zu characters, its path is not kept", decode->Path, length);
        length = 0;
    }
    memcpy(connection->Controller, source->StringPtr != NULL ? source->StringPtr : "", length);
    connection->Controller[length] = '\0';
    return connection;
}

static void
__AddGpio(
    _InOut_ struct __Decode*          decode,
    _In_    const ACPI_RESOURCE_GPIO* descriptor)
{
    struct AcpiConnection*  connection;
    enum AcpiConnectionKind kind;

    if (descriptor->ConnectionType == ACPI_RESOURCE_GPIO_TYPE_INT) {
        kind = AcpiConnectionGpioInterrupt;
    } else if (descriptor->ConnectionType == ACPI_RESOURCE_GPIO_TYPE_IO) {
        kind = AcpiConnectionGpioIo;
    } else {
        decode->Resources->Unsupported++;
        return;
    }

    connection = __AddConnection(decode, kind, &descriptor->ResourceSource);
    if (connection == NULL) {
        return;
    }
    connection->PinCount = descriptor->PinTableLength;
    if (descriptor->PinTableLength != 0 && descriptor->PinTable != NULL) {
        connection->FirstPin = descriptor->PinTable[0];
    }
    connection->Pull = descriptor->PinConfig;
    if (descriptor->Shareable == ACPI_SHARED) {
        connection->Flags |= DEVICE_CONNECTION_GPIO_SHARED;
    }

    // Trigger, polarity and wake only mean something for an interrupt. A
    // GpioIo descriptor has its I/O restriction in their place.
    if (kind != AcpiConnectionGpioInterrupt) {
        return;
    }
    if (descriptor->Triggering == ACPI_LEVEL_SENSITIVE) {
        connection->Flags |= DEVICE_CONNECTION_GPIO_LEVEL;
    }
    if (descriptor->Polarity == ACPI_ACTIVE_LOW) {
        connection->Flags |= DEVICE_CONNECTION_GPIO_ACTIVE_LOW;
    } else if (descriptor->Polarity == ACPI_ACTIVE_BOTH) {
        connection->Flags |= DEVICE_CONNECTION_GPIO_ACTIVE_BOTH;
    }
    if (descriptor->WakeCapable == ACPI_WAKE_CAPABLE) {
        connection->Flags |= DEVICE_CONNECTION_GPIO_WAKE;
    }
}

static void
__AddSerialBus(
    _InOut_ struct __Decode*     decode,
    _In_    const ACPI_RESOURCE* resource)
{
    const ACPI_RESOURCE_COMMON_SERIALBUS* common = &resource->Data.CommonSerialBus;
    struct AcpiConnection*                connection;

    switch (common->Type) {
        case ACPI_RESOURCE_SERIAL_TYPE_I2C:
            connection = __AddConnection(decode, AcpiConnectionI2c, &common->ResourceSource);
            if (connection != NULL) {
                connection->Address = resource->Data.I2cSerialBus.SlaveAddress;
                connection->Speed = resource->Data.I2cSerialBus.ConnectionSpeed;
                if (resource->Data.I2cSerialBus.AccessMode == ACPI_I2C_10BIT_MODE) {
                    connection->Flags |= DEVICE_CONNECTION_I2C_10BIT;
                }
            }
            return;
        case ACPI_RESOURCE_SERIAL_TYPE_SPI:
            connection = __AddConnection(decode, AcpiConnectionSpi, &common->ResourceSource);
            if (connection != NULL) {
                connection->Address = resource->Data.SpiSerialBus.DeviceSelection;
                connection->Speed = resource->Data.SpiSerialBus.ConnectionSpeed;
            }
            return;
        case ACPI_RESOURCE_SERIAL_TYPE_UART:
            connection = __AddConnection(decode, AcpiConnectionUart, &common->ResourceSource);
            if (connection != NULL) {
                connection->Speed = resource->Data.UartSerialBus.DefaultBaudRate;
            }
            return;
        default:
            decode->Resources->Unsupported++;
            return;
    }
}

// An address descriptor (Word, DWord, QWord or Extended). Only a memory or
// I/O range that the device uses is kept. Bridges produce ranges for the
// devices behind them, and bus number ranges are no resource of the device.
static void
__AddAddress(
    _InOut_ struct __Decode*     decode,
    _In_    const ACPI_RESOURCE* resource)
{
    ACPI_RESOURCE_ADDRESS64 address;
    ACPI_STATUS             status;

    if (resource->Type == ACPI_RESOURCE_TYPE_EXTENDED_ADDRESS64) {
        address.ResourceType = resource->Data.ExtAddress64.ResourceType;
        address.ProducerConsumer = resource->Data.ExtAddress64.ProducerConsumer;
        address.Address = resource->Data.ExtAddress64.Address;
    } else {
        status = AcpiResourceToAddress64((ACPI_RESOURCE*)resource, &address);
        if (ACPI_FAILURE(status)) {
            NOTICE("acpi: an address descriptor of %s can't be read: %s", decode->Path,
                   AcpiFormatException(status));
            decode->Resources->Unsupported++;
            return;
        }
    }

    if (address.ProducerConsumer != ACPI_CONSUMER) {
        decode->Resources->Unsupported++;
        return;
    }

    if (address.ResourceType == ACPI_MEMORY_RANGE) {
        __AddRange(decode, AcpiRangeMemory, address.Address.Minimum, address.Address.AddressLength);
    } else if (address.ResourceType == ACPI_IO_RANGE) {
        __AddPorts(decode, address.Address.Minimum, address.Address.AddressLength);
    } else {
        decode->Resources->Unsupported++;
    }
}

// Sorts one descriptor to the function that keeps it.
static void
__AddDescriptor(
    _InOut_ struct __Decode*     decode,
    _In_    const ACPI_RESOURCE* resource)
{
    switch (resource->Type) {
        // The 24-bit descriptor holds bits 8 to 23 of the address and length.
        case ACPI_RESOURCE_TYPE_MEMORY24:
            __AddRange(decode, AcpiRangeMemory, (uint64_t)resource->Data.Memory24.Minimum << 8,
                       (uint64_t)resource->Data.Memory24.AddressLength << 8);
            return;
        case ACPI_RESOURCE_TYPE_MEMORY32:
            __AddRange(decode, AcpiRangeMemory, resource->Data.Memory32.Minimum,
                       resource->Data.Memory32.AddressLength);
            return;
        case ACPI_RESOURCE_TYPE_FIXED_MEMORY32:
            __AddRange(decode, AcpiRangeMemory, resource->Data.FixedMemory32.Address,
                       resource->Data.FixedMemory32.AddressLength);
            return;
        case ACPI_RESOURCE_TYPE_ADDRESS16:
        case ACPI_RESOURCE_TYPE_ADDRESS32:
        case ACPI_RESOURCE_TYPE_ADDRESS64:
        case ACPI_RESOURCE_TYPE_EXTENDED_ADDRESS64:
            __AddAddress(decode, resource);
            return;
        case ACPI_RESOURCE_TYPE_IO:
            __AddPorts(decode, resource->Data.Io.Minimum, resource->Data.Io.AddressLength);
            return;
        case ACPI_RESOURCE_TYPE_FIXED_IO:
            __AddPorts(decode, resource->Data.FixedIo.Address, resource->Data.FixedIo.AddressLength);
            return;
        case ACPI_RESOURCE_TYPE_EXTENDED_IRQ:
            __AddExtendedInterrupts(decode, &resource->Data.ExtendedIrq);
            return;
        case ACPI_RESOURCE_TYPE_IRQ:
            __AddLegacyInterrupts(decode, &resource->Data.Irq);
            return;
        case ACPI_RESOURCE_TYPE_GPIO:
            __AddGpio(decode, &resource->Data.Gpio);
            return;
        case ACPI_RESOURCE_TYPE_SERIAL_BUS:
            __AddSerialBus(decode, resource);
            return;
        default:
            decode->Resources->Unsupported++;
            return;
    }
}

/******************************************************************************
 * The template.
 *****************************************************************************/

// Finds the length of a resource template up to and with its end tag, by the
// descriptor headers only. ACPICA's conversion accepts a template without an
// end tag, but its list then has no end entry, so such a template is refused
// here. Returns 0 when the template has no end tag inside the buffer.
static size_t
__TemplateLength(
    _In_ const uint8_t* data,
    _In_ size_t         length)
{
    size_t offset = 0;
    size_t size;

    while (offset < length) {
        if (data[offset] & __AML_LARGE_DESCRIPTOR) {
            if (length - offset < __AML_LARGE_HEADER) {
                return 0;
            }
            size = __AML_LARGE_HEADER + ((size_t)data[offset + 1] | ((size_t)data[offset + 2] << 8));
        } else {
            size = 1 + __AML_SMALL_LENGTH(data[offset]);
            if (__AML_SMALL_TYPE(data[offset]) == __AML_END_TAG_TYPE) {
                return size <= length - offset ? offset + size : 0;
            }
        }
        if (size > length - offset) {
            return 0;
        }
        offset += size;
    }
    return 0;
}

// Converts the template and keeps each descriptor. Returns AE_OK, the status
// of a template that ACPICA refuses, or AE_NO_MEMORY.
static ACPI_STATUS
__DecodeTemplate(
    _InOut_ struct __Decode* decode,
    _In_    const uint8_t*   data,
    _In_    size_t           length)
{
    ACPI_RESOURCE* list;
    ACPI_RESOURCE* resource;
    ACPI_STATUS    status;
    size_t         used;

    used = __TemplateLength(data, length);
    if (used == 0) {
        return AE_AML_NO_RESOURCE_END_TAG;
    }
    if (used > UINT16_MAX) {
        return AE_AML_BUFFER_LIMIT;
    }

    status = AcpiBufferToResource((UINT8*)data, (UINT16)used, &list);
    if (ACPI_FAILURE(status)) {
        return status;
    }

    // The list ends with an end entry, as the template has an end tag. An
    // entry of length 0 would never move on, so it ends the walk as well.
    for (resource = list;
         resource->Type != ACPI_RESOURCE_TYPE_END_TAG && resource->Length != 0;
         resource = ACPI_NEXT_RESOURCE(resource)) {
        __AddDescriptor(decode, resource);
        if (decode->Status != OS_EOK) {
            ACPI_FREE(list);
            return AE_NO_MEMORY;
        }
    }
    ACPI_FREE(list);
    return AE_OK;
}

/******************************************************************************
 * The controllers of the connections.
 *****************************************************************************/

// Writes the absolute path with padded segments of the object that a
// connection's controller path names. The descriptor may write the path
// relative to the device (GIO0, ^GIO0) and without padding (\_SB.GIO0),
// while the bus finds the controller by the padded path of a published
// device. A path that names no object leaves ControllerPath empty, with one
// trace line, and the device then waits for that controller for good.
static void
__ResolveController(
    _In_    const struct __Decode* decode,
    _InOut_ struct AcpiConnection* connection)
{
    ACPI_HANDLE controller;
    ACPI_BUFFER name = { sizeof(connection->ControllerPath), connection->ControllerPath };
    ACPI_STATUS status;

    connection->ControllerPath[0] = '\0';
    if (connection->Controller[0] == '\0') {
        return;
    }

    status = AcpiGetHandle(decode->Handle, connection->Controller, &controller);
    if (ACPI_FAILURE(status)) {
        NOTICE("acpi: %s names the controller %s, which is no object (%s)",
               decode->Path, connection->Controller, AcpiFormatException(status));
        return;
    }

    status = AcpiGetName(controller, ACPI_FULL_PATHNAME, &name);
    if (ACPI_FAILURE(status)) {
        NOTICE("acpi: the path of the controller %s of %s does not fit (%s)",
               connection->Controller, decode->Path, AcpiFormatException(status));
        connection->ControllerPath[0] = '\0';
    }
}

/******************************************************************************
 * The calls of resources.h.
 *****************************************************************************/

// Empties a result after a failure and records why.
static void
__SetFailure(
    _InOut_ struct AcpiResources*   resources,
    _In_    enum AcpiResourcesState state,
    _In_    ACPI_STATUS             status)
{
    AcpiResourcesDestroy(resources);
    resources->State = state;
    resources->Failure = AcpiFormatException(status);
}

oserr_t
AcpiResourcesRead(
    _In_  void*                 handle,
    _In_  const char*           path,
    _Out_ struct AcpiResources* resources)
{
    struct __Decode decode = { .Resources = resources, .Handle = handle, .Path = path, .Status = OS_EOK };
    ACPI_BUFFER     buffer = { ACPI_ALLOCATE_BUFFER, NULL };
    ACPI_OBJECT*    object;
    ACPI_HANDLE     method;
    ACPI_STATUS     status;

    // ACPICA must only run on the AML thread (D12).
    if (!AcpiAmlThreadIsCurrent()) {
        ERROR("acpi: _CRS of %s was asked for outside the AML thread", path);
        return OS_EPERMISSIONS;
    }

    // Checking first tells a missing _CRS apart from one that fails with
    // AE_NOT_FOUND (a name it uses is missing).
    status = AcpiGetHandle(handle, METHOD_NAME__CRS, &method);
    if (ACPI_FAILURE(status)) {
        resources->State = AcpiResourcesNoMethod;
        return OS_EOK;
    }

    status = AcpiEvaluateObjectTyped(handle, METHOD_NAME__CRS, NULL, &buffer, ACPI_TYPE_BUFFER);
    if (ACPI_FAILURE(status)) {
        __SetFailure(resources, AcpiResourcesFailed, status);
        return OS_EOK;
    }

    object = buffer.Pointer;
    status = __DecodeTemplate(&decode, object->Buffer.Pointer, object->Buffer.Length);
    ACPI_FREE(buffer.Pointer);
    if (status == AE_NO_MEMORY) {
        __SetFailure(resources, AcpiResourcesFailed, status);
        return OS_EOK;
    }
    if (ACPI_FAILURE(status)) {
        __SetFailure(resources, AcpiResourcesRefused, status);
        return OS_EOK;
    }

    for (uint32_t i = 0; i < resources->ConnectionCount; i++) {
        __ResolveController(&decode, &resources->Connections[i]);
    }

    if (decode.RangesLeftOut != 0) {
        NOTICE("acpi: %s has %u memory and port ranges more than the %u that are kept",
               path, decode.RangesLeftOut, ACPI_RESOURCES_MAX_RANGES);
    }
    resources->State = AcpiResourcesDecoded;
    return OS_EOK;
}

void
AcpiResourcesDestroy(
    _InOut_ struct AcpiResources* resources)
{
    free(resources->Interrupts);
    free(resources->Connections);
    memset(resources, 0, sizeof(struct AcpiResources));
    resources->State = AcpiResourcesNotRead;
}
