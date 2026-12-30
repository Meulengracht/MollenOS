/**
 * MollenOS
 *
 * Copyright 2021, Philip Meulengracht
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
 * Conversions between DDK device descriptions and the structures of the
 * sys_device gracht protocol.
 */

#ifndef __DDK_CONVERT_DEVICE_H__
#define __DDK_CONVERT_DEVICE_H__

#include <ddk/devices/acpi.h>
#include <ddk/devices/bus.h>
#include <ddk/devices/device.h>
#include <ddk/devices/platform.h>
#include <ddk/devices/usb.h>
#include <stdlib.h>
#include <string.h>
#include <sys_device_service.h>

static inline char*
to_protocol_string(
    _In_ const char* in)
{
    if (!in || strlen(in) == 0) {
        return NULL;
    }
    return strdup(in);
}

static inline void
to_sys_device_identification(
    _In_  DeviceIdentification_t*           in,
    _Out_ struct sys_device_identification* out)
{
    out->description  = to_protocol_string(in->Description);
    out->manufacturer = to_protocol_string(in->Manufacturer);
    out->product      = to_protocol_string(in->Product);
    out->revision     = to_protocol_string(in->Revision);
    out->serial       = to_protocol_string(in->Serial);
}

static inline void
to_sys_device_base(
    _In_  Device_t*               in,
    _Out_ struct sys_device_base* out)
{
    out->id                         = in->Id;
    out->parent_id                  = in->ParentId;
    out->identification.vendor_id   = in->VendorId;
    out->identification.product_id  = in->ProductId;
    out->identification.class       = in->Class;
    out->identification.subclass    = in->Subclass;
    to_sys_device_identification(&in->Identification, &out->identification);
}

static inline void
to_sys_bus_io(
    _In_  DeviceIo_t*        in,
    _Out_ struct sys_bus_io* out)
{
    out->id = in->Id;
    switch (in->Type) {
        case DeviceIoMemoryBased: {
            sys_bus_io_access_set_bus_io_memory(out, &(struct sys_bus_io_memory) {
                .physical_base = in->Access.Memory.PhysicalBase,
                .virtual_base  = in->Access.Memory.VirtualBase,
                .length        = in->Access.Memory.Length
            });
        } break;
        case DeviceIoPortBased: {
            sys_bus_io_access_set_bus_io_port(out, &(struct sys_bus_io_port) {
                .base   = in->Access.Port.Base,
                .length = in->Access.Port.Length
            });
        } break;
        case DeviceIoPinBased: {
            sys_bus_io_access_set_bus_io_pin(out, &(struct sys_bus_io_pin) {
                .port = in->Access.Pin.Port,
                .pin  = in->Access.Pin.Pin
            });
        } break;
        case DeviceIoInvalid: {
            // Keep unused entries so PCI BAR indices stay unchanged. An empty
            // entry still needs a valid union tag to pass the generated validator.
            out->id = UUID_INVALID;
            sys_bus_io_access_set_bus_io_memory(out, &(struct sys_bus_io_memory){ 0 });
        } break;
        default: break;
    }
}

static inline void
to_sys_device_bus(
    _In_  BusDevice_t*           in,
    _Out_ struct sys_device_bus* out)
{
    out->id                         = in->Base.Id;
    out->parent_id                  = in->Base.ParentId;
    out->identification.vendor_id   = in->Base.VendorId;
    out->identification.product_id  = in->Base.ProductId;
    out->identification.class       = in->Base.Class;
    out->identification.subclass    = in->Base.Subclass;
    to_sys_device_identification(&in->Base.Identification, &out->identification);

    out->irq_line           = in->InterruptLine;
    out->irq_pin            = in->InterruptPin;
    out->acpi_conform_flags = in->InterruptAcpiConform;
    out->type               = (enum sys_bus_type)in->Type;
    out->segment            = in->Segment;
    out->bus                = in->Bus;
    out->slot               = in->Slot;
    out->function           = in->Function;

    sys_device_bus_ios_add(out, DEVICEMANAGER_MAX_IOSPACES);
    for (int i = 0; i < DEVICEMANAGER_MAX_IOSPACES; i++) {
        struct sys_bus_io* io = sys_device_bus_ios_get(out, i);
        to_sys_bus_io(&in->IoSpaces[i], io);
    }
}

static inline void
to_sys_device_usb(
    _In_  UsbDevice_t*           in,
    _Out_ struct sys_device_usb* out)
{
    out->id                         = in->Base.Id;
    out->parent_id                  = in->Base.ParentId;
    out->identification.vendor_id   = in->Base.VendorId;
    out->identification.product_id  = in->Base.ProductId;
    out->identification.class       = in->Base.Class;
    out->identification.subclass    = in->Base.Subclass;
    to_sys_device_identification(&in->Base.Identification, &out->identification);

    out->controller_device_id = in->DeviceContext.ControllerDeviceId;
    out->controller_driver_id = in->DeviceContext.ControllerDriverId;
    out->hub_device_id        = in->DeviceContext.HubDeviceId;
    out->hub_driver_id        = in->DeviceContext.HubDriverId;
    out->hub_address          = in->DeviceContext.HubAddress;
    out->port_address         = in->DeviceContext.PortAddress;
    out->device_address       = in->DeviceContext.DeviceAddress;
    out->configuration_index  = in->DeviceContext.ConfigurationIndex;
    out->configuration_length = in->DeviceContext.ConfigurationLength;
    out->device_mps           = in->DeviceContext.DeviceMps;
    out->speed                = in->DeviceContext.Speed;
}

static inline oserr_t
to_sys_device_platform(
    _In_  PlatformDevice_t*           in,
    _Out_ struct sys_device_platform* out)
{
    unsigned int                   i;
    struct sys_platform_register*  reg;
    struct sys_platform_interrupt* interrupt;

    out->id                         = in->Base.Id;
    out->parent_id                  = in->Base.ParentId;
    out->identification.vendor_id   = in->Base.VendorId;
    out->identification.product_id  = in->Base.ProductId;
    out->identification.class       = in->Base.Class;
    out->identification.subclass    = in->Base.Subclass;
    to_sys_device_identification(&in->Base.Identification, &out->identification);
    out->version       = in->Version;
    out->pending       = in->Pending;
    out->firmware_node = in->FirmwareNode;
    out->compatibles   = malloc(in->CompatibleLength);
    if (out->compatibles == NULL) {
        return OS_EOOM;
    }
    out->compatibles_count = in->CompatibleLength;
    memcpy(out->compatibles, in->Compatibles, in->CompatibleLength);
    if (in->RegisterCount) {
        out->registers = calloc(in->RegisterCount, sizeof(*out->registers));
        if (out->registers == NULL) {
            return OS_EOOM;
        }
    }
    out->registers_count = in->RegisterCount;
    for (i = 0; i < in->RegisterCount; i++) {
        reg         = sys_device_platform_registers_get(out, i);
        reg->base   = in->Registers[i].Base;
        reg->length = in->Registers[i].Length;
    }
    if (in->InterruptCount) {
        out->interrupts = calloc(in->InterruptCount, sizeof(*out->interrupts));
        if (out->interrupts == NULL) {
            return OS_EOOM;
        }
    }
    out->interrupts_count = in->InterruptCount;
    for (i = 0; i < in->InterruptCount; i++) {
        interrupt             = sys_device_platform_interrupts_get(out, i);
        interrupt->controller = in->Interrupts[i].Controller;
        interrupt->number     = in->Interrupts[i].Number;
        interrupt->type       = in->Interrupts[i].Type;
    }
    return OS_EOK;
}

// The protocol string of a fixed-size field. An empty field becomes NULL, as
// in to_protocol_string.
static inline oserr_t
to_sys_device_acpi_string(
    _In_  const char* in,
    _Out_ char**      out)
{
    *out = NULL;
    if (in[0] == '\0') {
        return OS_EOK;
    }
    *out = strdup(in);
    if (*out == NULL) {
        return OS_EOOM;
    }
    return OS_EOK;
}

static inline oserr_t
to_sys_device_acpi(
    _In_  AcpiDevice_t*           in,
    _Out_ struct sys_device_acpi* out)
{
    oserr_t status;

    out->id                         = in->Base.Id;
    out->parent_id                  = in->Base.ParentId;
    out->identification.vendor_id   = in->Base.VendorId;
    out->identification.product_id  = in->Base.ProductId;
    out->identification.class       = in->Base.Class;
    out->identification.subclass    = in->Base.Subclass;
    to_sys_device_identification(&in->Base.Identification, &out->identification);
    out->version = in->Version;
    out->status  = in->Status;
    out->flags   = in->Flags;
    out->ids     = malloc(in->IdLength);
    if (out->ids == NULL) {
        return OS_EOOM;
    }
    out->ids_count = in->IdLength;
    memcpy(out->ids, in->Ids, in->IdLength);

    status = to_sys_device_acpi_string(in->Uid, &out->uid);
    if (status != OS_EOK) {
        return status;
    }
    return to_sys_device_acpi_string(in->Path, &out->path);
}

// The size a description of the kind must have.
static inline size_t
to_sys_device_length(
    _In_ enum DeviceDescriptionKind kind)
{
    switch (kind) {
        case DeviceDescriptionBase:     return sizeof(Device_t);
        case DeviceDescriptionBus:      return sizeof(BusDevice_t);
        case DeviceDescriptionUsb:      return sizeof(UsbDevice_t);
        case DeviceDescriptionPlatform: return sizeof(PlatformDevice_t);
        case DeviceDescriptionAcpi:     return sizeof(AcpiDevice_t);
    }
    return 0;
}

/**
 * @brief Converts a description of a known kind into its protocol variant.
 * The kind picks the variant, and the description's Length must match it.
 *
 * @param in   The description. Platform and ACPI descriptions must also pass
 *             their Validate check.
 * @param kind The kind of the description.
 * @param out  Receives the protocol form. Release it with sys_device_destroy.
 *             On failure nothing is left to release.
 * @return OS_EOK, OS_EINVALPARAMS for an unknown kind, a Length that does
 *         not match it or a description that fails its check, or OS_EOOM.
 */
static inline oserr_t
to_sys_device_kind(
    _In_  Device_t*                  in,
    _In_  enum DeviceDescriptionKind kind,
    _Out_ struct sys_device*         out)
{
    size_t  length = to_sys_device_length(kind);
    oserr_t status = OS_EOK;

    sys_device_init(out);
    if (length == 0 || in->Kind != kind || in->Length != length) {
        return OS_EINVALPARAMS;
    }

    switch (kind) {
        case DeviceDescriptionBase:
            out->content_type = SYS_DEVICE_CONTENT_BASE;
            to_sys_device_base(in, &out->content.base);
            break;
        case DeviceDescriptionBus:
            out->content_type = SYS_DEVICE_CONTENT_BUS;
            to_sys_device_bus((BusDevice_t*)in, &out->content.bus);
            break;
        case DeviceDescriptionUsb:
            out->content_type = SYS_DEVICE_CONTENT_USB;
            to_sys_device_usb((UsbDevice_t*)in, &out->content.usb);
            break;
        case DeviceDescriptionPlatform:
            if (!PlatformDeviceValidate((PlatformDevice_t*)in)) {
                return OS_EINVALPARAMS;
            }
            out->content_type = SYS_DEVICE_CONTENT_PLATFORM;
            status = to_sys_device_platform((PlatformDevice_t*)in, &out->content.platform);
            break;
        case DeviceDescriptionAcpi:
            if (!AcpiDeviceValidate((AcpiDevice_t*)in)) {
                return OS_EINVALPARAMS;
            }
            out->content_type = SYS_DEVICE_CONTENT_ACPI;
            status = to_sys_device_acpi((AcpiDevice_t*)in, &out->content.acpi);
            break;
    }

    if (status != OS_EOK) {
        sys_device_destroy(out);
        sys_device_init(out);
        return status;
    }
    return OS_EOK;
}

/**
 * @brief Converts a description using its Kind field.
 * Drivers use this for the descriptions they hold (their own device, or one
 * they register). deviced knows the kind of every device it keeps and calls
 * to_sys_device_kind instead.
 *
 * @param in  The description.
 * @param out Receives the protocol form, as for to_sys_device_kind.
 * @return OS_EINVALPARAMS when Kind is unknown or Length does not match it,
 *         otherwise the result of to_sys_device_kind.
 */
static inline oserr_t
to_sys_device(
    _In_  Device_t*          in,
    _Out_ struct sys_device* out)
{
    return to_sys_device_kind(in, in->Kind, out);
}

static inline char*
from_protocol_string(
    _In_ const char* in)
{
    if (!in || strlen(in) == 0) {
        return NULL;
    }
    return strdup(in);
}

static inline void
from_sys_device_identification(
    _In_  const struct sys_device_identification* in,
    _Out_ DeviceIdentification_t*                 out)
{
    out->Description  = from_protocol_string(in->description);
    out->Manufacturer = from_protocol_string(in->manufacturer);
    out->Product      = from_protocol_string(in->product);
    out->Revision     = from_protocol_string(in->revision);
    out->Serial       = from_protocol_string(in->serial);
}

static inline void
from_sys_device_base(
    _In_  const struct sys_device_base* in,
    _Out_ Device_t*                     out)
{
    out->Id        = in->id;
    out->ParentId  = in->parent_id;
    out->Kind      = DeviceDescriptionBase;
    out->Length    = sizeof(Device_t);
    out->VendorId  = in->identification.vendor_id;
    out->ProductId = in->identification.product_id;
    out->Class     = in->identification.class;
    out->Subclass  = in->identification.subclass;
    from_sys_device_identification(&in->identification, &out->Identification);
}

static inline void
from_sys_bus_io(
    _In_  const struct sys_bus_io* in,
    _Out_ DeviceIo_t*              out)
{
    if (in->id == UUID_INVALID && in->access_type == SYS_BUS_IO_ACCESS_MEMORY &&
        in->access.memory.length == 0 && in->access.memory.physical_base == 0 &&
        in->access.memory.virtual_base == 0) {
        memset(out, 0, sizeof(*out));
        out->Type = DeviceIoInvalid;
        return;
    }
    out->Id = in->id;
    switch (in->access_type) {
        case SYS_BUS_IO_ACCESS_MEMORY: {
            out->Type                       = DeviceIoMemoryBased;
            out->Access.Memory.PhysicalBase = in->access.memory.physical_base;
            out->Access.Memory.VirtualBase  = in->access.memory.virtual_base;
            out->Access.Memory.Length       = in->access.memory.length;
        } break;
        case SYS_BUS_IO_ACCESS_PORT: {
            out->Type               = DeviceIoPortBased;
            out->Access.Port.Base   = in->access.port.base;
            out->Access.Port.Length = in->access.port.length;
        } break;
        case SYS_BUS_IO_ACCESS_PIN: {
            out->Type            = DeviceIoPinBased;
            out->Access.Pin.Port = in->access.pin.port;
            out->Access.Pin.Pin  = in->access.pin.pin;
        } break;
        default: break;
    }
}

static inline void
from_sys_device_bus(
    _In_  struct sys_device_bus* in,
    _Out_ BusDevice_t*           out)
{
    memset(out, 0, sizeof(BusDevice_t));
    out->Base.Id        = in->id;
    out->Base.ParentId  = in->parent_id;
    out->Base.Kind      = DeviceDescriptionBus;
    out->Base.Length    = sizeof(BusDevice_t);
    out->Base.VendorId  = in->identification.vendor_id;
    out->Base.ProductId = in->identification.product_id;
    out->Base.Class     = in->identification.class;
    out->Base.Subclass  = in->identification.subclass;
    from_sys_device_identification(&in->identification, &out->Base.Identification);

    for (unsigned int i = 0; i < in->ios_count; i++) {
        struct sys_bus_io* io = sys_device_bus_ios_get(in, i);
        from_sys_bus_io(io, &out->IoSpaces[i]);
    }

    out->InterruptLine        = in->irq_line;
    out->InterruptPin         = in->irq_pin;
    out->InterruptAcpiConform = in->acpi_conform_flags;
    out->Type                 = (BusType_t)in->type;
    out->Segment              = in->segment;
    out->Bus                  = in->bus;
    out->Slot                 = in->slot;
    out->Function             = in->function;
}

static inline void
from_sys_device_usb(
    _In_  const struct sys_device_usb* in,
    _Out_ UsbDevice_t*                 out)
{
    out->Base.Id        = in->id;
    out->Base.ParentId  = in->parent_id;
    out->Base.Kind      = DeviceDescriptionUsb;
    out->Base.Length    = sizeof(UsbDevice_t);
    out->Base.VendorId  = in->identification.vendor_id;
    out->Base.ProductId = in->identification.product_id;
    out->Base.Class     = in->identification.class;
    out->Base.Subclass  = in->identification.subclass;
    from_sys_device_identification(&in->identification, &out->Base.Identification);

    out->DeviceContext.ControllerDeviceId  = in->controller_device_id;
    out->DeviceContext.ControllerDriverId  = in->controller_driver_id;
    out->DeviceContext.HubDeviceId         = in->hub_device_id;
    out->DeviceContext.HubDriverId         = in->hub_driver_id;
    out->DeviceContext.HubAddress          = in->hub_address;
    out->DeviceContext.PortAddress         = in->port_address;
    out->DeviceContext.DeviceAddress       = in->device_address;
    out->DeviceContext.ConfigurationIndex  = in->configuration_index;
    out->DeviceContext.ConfigurationLength = in->configuration_length;
    out->DeviceContext.DeviceMps           = in->device_mps;
    out->DeviceContext.Speed               = in->speed;
}

static inline Device_t*
from_sys_device_platform(
    _In_ const struct sys_device_platform* in)
{
    PlatformDevice_t* out;
    unsigned int      i;

    if (!in->compatibles_count || in->compatibles_count > PLATFORM_DEVICE_MAX_COMPATIBLES ||
        in->registers_count > PLATFORM_DEVICE_MAX_REGISTERS) {
        return NULL;
    }
    if (in->interrupts_count > PLATFORM_DEVICE_MAX_INTERRUPTS || in->compatibles == NULL) {
        return NULL;
    }
    if ((in->registers_count && in->registers == NULL) ||
        (in->interrupts_count && in->interrupts == NULL)) {
        return NULL;
    }
    out = calloc(1, sizeof(*out));
    if (out == NULL) {
        return NULL;
    }
    out->Base.Kind        = DeviceDescriptionPlatform;
    out->Base.Length      = sizeof(*out);
    out->Version          = in->version;
    out->Pending          = in->pending;
    out->FirmwareNode     = in->firmware_node;
    out->CompatibleLength = in->compatibles_count;
    memcpy(out->Compatibles, in->compatibles, in->compatibles_count);
    out->RegisterCount  = in->registers_count;
    out->InterruptCount = in->interrupts_count;
    for (i = 0; i < out->RegisterCount; i++) {
        out->Registers[i].Base   = in->registers[i].base;
        out->Registers[i].Length = in->registers[i].length;
    }
    for (i = 0; i < out->InterruptCount; i++) {
        out->Interrupts[i].Controller = in->interrupts[i].controller;
        out->Interrupts[i].Number     = in->interrupts[i].number;
        out->Interrupts[i].Type       = in->interrupts[i].type;
    }
    if (!PlatformDeviceValidate(out)) {
        free(out);
        return NULL;
    }
    out->Base.Id        = in->id;
    out->Base.ParentId  = in->parent_id;
    out->Base.VendorId  = in->identification.vendor_id;
    out->Base.ProductId = in->identification.product_id;
    out->Base.Class     = in->identification.class;
    out->Base.Subclass  = in->identification.subclass;
    from_sys_device_identification(&in->identification, &out->Base.Identification);
    return &out->Base;
}

// Copies one string of the protocol into a fixed-size field. NULL is an empty
// string. A string that does not fit is refused.
static inline int
from_sys_device_acpi_string(
    _In_  const char* in,
    _Out_ char*       out,
    _In_  size_t      size)
{
    size_t length;

    out[0] = '\0';
    if (in == NULL) {
        return 1;
    }
    length = strnlen(in, size);
    if (length == size) {
        return 0;
    }
    memcpy(out, in, length + 1);
    return 1;
}

static inline Device_t*
from_sys_device_acpi(
    _In_ const struct sys_device_acpi* in)
{
    AcpiDevice_t* out;

    if (!in->ids_count || in->ids_count > ACPI_DEVICE_MAX_IDS || in->ids == NULL) {
        return NULL;
    }

    out = calloc(1, sizeof(*out));
    if (out == NULL) {
        return NULL;
    }
    out->Base.Kind   = DeviceDescriptionAcpi;
    out->Base.Length = sizeof(*out);
    out->Version     = in->version;
    out->Status      = in->status;
    out->Flags       = in->flags;
    out->IdLength    = in->ids_count;
    memcpy(out->Ids, in->ids, in->ids_count);
    if (!from_sys_device_acpi_string(in->uid, out->Uid, sizeof(out->Uid)) ||
        !from_sys_device_acpi_string(in->path, out->Path, sizeof(out->Path)) ||
        !AcpiDeviceValidate(out)) {
        free(out);
        return NULL;
    }
    out->Base.Id        = in->id;
    out->Base.ParentId  = in->parent_id;
    out->Base.VendorId  = in->identification.vendor_id;
    out->Base.ProductId = in->identification.product_id;
    out->Base.Class     = in->identification.class;
    out->Base.Subclass  = in->identification.subclass;
    from_sys_device_identification(&in->identification, &out->Base.Identification);
    return &out->Base;
}

static inline Device_t*
from_sys_device(
    _In_ const struct sys_device* in)
{
    Device_t* out = NULL;

    switch (in->content_type) {
        case SYS_DEVICE_CONTENT_PLATFORM:
            return from_sys_device_platform(&in->content.platform);
        case SYS_DEVICE_CONTENT_ACPI:
            return from_sys_device_acpi(&in->content.acpi);
        case SYS_DEVICE_CONTENT_BASE: {
            out = malloc(sizeof(Device_t));
            if (out == NULL) {
                return NULL;
            }
            from_sys_device_base(&in->content.base, out);
        } break;
        case SYS_DEVICE_CONTENT_BUS: {
            out = malloc(sizeof(BusDevice_t));
            if (out == NULL) {
                return NULL;
            }
            from_sys_device_bus((struct sys_device_bus*)&in->content.bus, (BusDevice_t*)out);
        } break;
        case SYS_DEVICE_CONTENT_USB: {
            out = malloc(sizeof(UsbDevice_t));
            if (out == NULL) {
                return NULL;
            }
            from_sys_device_usb(&in->content.usb, (UsbDevice_t*)out);
        } break;
        default: break;
    }
    return out;
}

#endif //!__DDK_CONVERT_DEVICE_H__
