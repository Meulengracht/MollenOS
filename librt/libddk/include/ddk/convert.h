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
 * Conversions between the device, filesystem and USB types of the DDK and the
 * structures of the gracht protocols. The conversions of the file and storage
 * types of libos are in os/convert/file.h.
 */

#ifndef __DDK_CONVERT_H__
#define __DDK_CONVERT_H__

#include <os/convert/file.h>
#include <os/convert/grants.h>

#include <ddk/storage.h>
#include <ddk/devices/device.h>
#include <ddk/devices/usb.h>
#include <ddk/devices/bus.h>
#include <ddk/devices/platform.h>
#include <ddk/devices/acpi.h>
#include <ddk/filesystem.h>

#include <os/types/file.h>
#include <os/types/storage.h>
#include <os/types/process.h>

#include <stdlib.h>

#include <sys_device_service.h>
#include <sys_file_service.h>
#include <sys_process_service.h>
#include <ctt_filesystem_service.h>
#include <ctt_usbhost_service.h>

static void from_sys_disk_descriptor_ddk(struct sys_disk_descriptor* in, StorageDescriptor_t* out)
{
    size_t serialLen = strnlen(in->serial, sizeof(out->Serial) - 1);
    size_t modelLen  = strnlen(in->model, sizeof(out->Model) - 1);

    out->DeviceID = in->device_id;
    out->DriverID = in->driver_id;
    out->Flags = (unsigned int)in->flags;
    out->SectorSize = in->geometry.sector_size;
    out->SectorCount = in->geometry.sectors_total;
    out->LUNCount = in->geometry.lun_count;
    out->SectorsPerCylinder = in->geometry.sectors_per_cylinder;

    memcpy(&out->Serial[0], in->serial, serialLen);
    out->Serial[serialLen] = 0;
    memcpy(&out->Model[0], in->model, modelLen);
    out->Model[modelLen] = 0;
}

static void to_sys_disk_descriptor_ddk(StorageDescriptor_t* in, struct sys_disk_descriptor* out)
{
    out->device_id = in->DeviceID;
    out->driver_id = in->DriverID;
    out->flags = (enum sys_storage_flags)in->Flags;
    out->geometry.sector_size = in->SectorSize;
    out->geometry.sectors_total = in->SectorCount;
    out->geometry.lun_count = in->LUNCount;
    out->geometry.sectors_per_cylinder = in->SectorsPerCylinder;
    out->serial = &in->Serial[0];
    out->model = &in->Model[0];
}

static char* to_protocol_string(const char* in)
{
    if (!in || strlen(in) == 0) {
        return NULL;
    }
    return strdup(in);
}

static void to_sys_device_identification(DeviceIdentification_t* in, struct sys_device_identification* out)
{
    out->description  = to_protocol_string(in->Description);
    out->manufacturer = to_protocol_string(in->Manufacturer);
    out->product      = to_protocol_string(in->Product);
    out->revision     = to_protocol_string(in->Revision);
    out->serial       = to_protocol_string(in->Serial);
}

static void to_sys_device_base(Device_t* in, struct sys_device_base* out)
{
    out->id = in->Id;
    out->parent_id = in->ParentId;
    out->identification.vendor_id = in->VendorId;
    out->identification.product_id = in->ProductId;
    out->identification.class = in->Class;
    out->identification.subclass = in->Subclass;
    to_sys_device_identification(&in->Identification, &out->identification);
}

static void to_sys_bus_io(DeviceIo_t* in, struct sys_bus_io* out)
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
                .base = in->Access.Port.Base,
                .length = in->Access.Port.Length
            });
        } break;
        case DeviceIoPinBased: {
            sys_bus_io_access_set_bus_io_pin(out, &(struct sys_bus_io_pin) {
                    .port = in->Access.Pin.Port,
                    .pin = in->Access.Pin.Pin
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

static void to_sys_device_bus(BusDevice_t* in, struct sys_device_bus* out)
{
    out->id = in->Base.Id;
    out->parent_id = in->Base.ParentId;
    out->identification.vendor_id = in->Base.VendorId;
    out->identification.product_id = in->Base.ProductId;
    out->identification.class = in->Base.Class;
    out->identification.subclass = in->Base.Subclass;
    to_sys_device_identification(&in->Base.Identification, &out->identification);

    out->irq_line = in->InterruptLine;
    out->irq_pin = in->InterruptPin;
    out->acpi_conform_flags = in->InterruptAcpiConform;
    out->type = (enum sys_bus_type)in->Type;
    out->segment = in->Segment;
    out->bus = in->Bus;
    out->slot = in->Slot;
    out->function = in->Function;

    sys_device_bus_ios_add(out, DEVICEMANAGER_MAX_IOSPACES);
    for (int __i = 0; __i < DEVICEMANAGER_MAX_IOSPACES; __i++) {
        struct sys_bus_io* io = sys_device_bus_ios_get(out, __i);
        to_sys_bus_io(&in->IoSpaces[__i], io);
    }
}

static void to_sys_device_usb(UsbDevice_t* in, struct sys_device_usb* out)
{
    out->id                        = in->Base.Id;
    out->parent_id                 = in->Base.ParentId;
    out->identification.vendor_id  = in->Base.VendorId;
    out->identification.product_id = in->Base.ProductId;
    out->identification.class      = in->Base.Class;
    out->identification.subclass   = in->Base.Subclass;
    to_sys_device_identification(&in->Base.Identification, &out->identification);

    out->controller_device_id = in->DeviceContext.controller_device_id;
    out->controller_driver_id = in->DeviceContext.controller_driver_id;
    out->hub_device_id        = in->DeviceContext.hub_device_id;
    out->hub_driver_id        = in->DeviceContext.hub_driver_id;
    out->hub_address          = in->DeviceContext.hub_address;
    out->port_address         = in->DeviceContext.port_address;
    out->device_address       = in->DeviceContext.device_address;
    out->configuration_length = in->DeviceContext.configuration_length;
    out->device_mps           = in->DeviceContext.device_mps;
    out->speed                = in->DeviceContext.speed;
}

static oserr_t
to_sys_device_platform(
    _In_ PlatformDevice_t* in,
    _Out_ struct sys_device_platform* out)
{
    unsigned int i;
    struct sys_platform_register* reg;
    struct sys_platform_interrupt* interrupt;

    out->id = in->Base.Id;
    out->parent_id = in->Base.ParentId;
    out->identification.vendor_id = in->Base.VendorId;
    out->identification.product_id = in->Base.ProductId;
    out->identification.class = in->Base.Class;
    out->identification.subclass = in->Base.Subclass;
    to_sys_device_identification(&in->Base.Identification, &out->identification);
    out->version = in->Version;
    out->pending = in->Pending;
    out->firmware_node = in->FirmwareNode;
    out->compatibles = malloc(in->CompatibleLength);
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
        reg = sys_device_platform_registers_get(out, i);
        reg->base = in->Registers[i].Base;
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
        interrupt = sys_device_platform_interrupts_get(out, i);
        interrupt->controller = in->Interrupts[i].Controller;
        interrupt->number = in->Interrupts[i].Number;
        interrupt->type = in->Interrupts[i].Type;
    }
    return OS_EOK;
}

// The protocol string of a fixed-size field. An empty field becomes NULL, as
// in to_protocol_string.
static oserr_t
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

static oserr_t
to_sys_device_acpi(
    _In_  AcpiDevice_t*           in,
    _Out_ struct sys_device_acpi* out)
{
    oserr_t status;

    out->id = in->Base.Id;
    out->parent_id = in->Base.ParentId;
    out->identification.vendor_id = in->Base.VendorId;
    out->identification.product_id = in->Base.ProductId;
    out->identification.class = in->Base.Class;
    out->identification.subclass = in->Base.Subclass;
    to_sys_device_identification(&in->Base.Identification, &out->identification);
    out->version = in->Version;
    out->status = in->Status;
    out->flags = in->Flags;
    out->ids = malloc(in->IdLength);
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
static size_t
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
static oserr_t
to_sys_device_kind(
    _In_  Device_t*                  in,
    _In_  enum DeviceDescriptionKind kind,
    _Out_ struct sys_device*         out)
{
    size_t  length = to_sys_device_length(kind);
    oserr_t status = OS_EOK;

    sys_device_init(out);
    if (length == 0 || in->Length != length) {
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

// The description sizes must differ, as to_sys_device tells the kinds apart
// by Length.
_Static_assert(sizeof(BusDevice_t) != sizeof(Device_t) && sizeof(UsbDevice_t) != sizeof(Device_t) &&
               sizeof(PlatformDevice_t) != sizeof(Device_t) && sizeof(AcpiDevice_t) != sizeof(Device_t) &&
               sizeof(UsbDevice_t) != sizeof(BusDevice_t) && sizeof(PlatformDevice_t) != sizeof(BusDevice_t) &&
               sizeof(AcpiDevice_t) != sizeof(BusDevice_t) && sizeof(PlatformDevice_t) != sizeof(UsbDevice_t) &&
               sizeof(AcpiDevice_t) != sizeof(UsbDevice_t) && sizeof(AcpiDevice_t) != sizeof(PlatformDevice_t),
               "two device descriptions have the same size");

/**
 * @brief Converts a description whose kind is only known from its Length.
 * Drivers use this for the descriptions they hold (their own device, or one
 * they register). deviced knows the kind of every device it keeps and calls
 * to_sys_device_kind instead.
 *
 * @param in  The description.
 * @param out Receives the protocol form, as for to_sys_device_kind.
 * @return OS_EINVALPARAMS when Length is no known size, otherwise the result
 *         of to_sys_device_kind.
 */
static oserr_t to_sys_device(Device_t* in, struct sys_device* out)
{
    enum DeviceDescriptionKind kinds[] = {
        DeviceDescriptionBase, DeviceDescriptionBus, DeviceDescriptionUsb,
        DeviceDescriptionPlatform, DeviceDescriptionAcpi
    };

    for (size_t i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++) {
        if (in->Length == to_sys_device_length(kinds[i])) {
            return to_sys_device_kind(in, kinds[i], out);
        }
    }
    sys_device_init(out);
    return OS_EINVALPARAMS;
}

static char* from_protocol_string(const char* in)
{
    if (!in || strlen(in) == 0) {
        return NULL;
    }
    return strdup(in);
}

static void from_sys_device_identification(const struct sys_device_identification* in, DeviceIdentification_t* out)
{
    out->Description = from_protocol_string(in->description);
    out->Manufacturer = from_protocol_string(in->manufacturer);
    out->Product = from_protocol_string(in->product);
    out->Revision = from_protocol_string(in->revision);
    out->Serial = from_protocol_string(in->serial);
}

static void from_sys_device_base(const struct sys_device_base* in, Device_t* out)
{
    out->Id = in->id;
    out->ParentId = in->parent_id;
    out->Length = sizeof(Device_t);
    out->VendorId = in->identification.vendor_id;
    out->ProductId = in->identification.product_id;
    out->Class = in->identification.class;
    out->Subclass = in->identification.subclass;
    from_sys_device_identification(&in->identification, &out->Identification);
}

static void from_sys_bus_io(const struct sys_bus_io* in, DeviceIo_t* out)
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

static void from_sys_device_bus(struct sys_device_bus* in, BusDevice_t* out)
{
    memset(out, 0, sizeof(BusDevice_t));
    out->Base.Id = in->id;
    out->Base.ParentId = in->parent_id;
    out->Base.Length = sizeof(BusDevice_t);
    out->Base.VendorId = in->identification.vendor_id;
    out->Base.ProductId = in->identification.product_id;
    out->Base.Class = in->identification.class;
    out->Base.Subclass = in->identification.subclass;
    from_sys_device_identification(&in->identification, &out->Base.Identification);

    for (int i = 0; i < in->ios_count; i++) {
        struct sys_bus_io* io = sys_device_bus_ios_get(in, i);
        from_sys_bus_io(io, &out->IoSpaces[i]);
    }

    out->InterruptLine = in->irq_line;
    out->InterruptPin = in->irq_pin;
    out->InterruptAcpiConform = in->acpi_conform_flags;
    out->Type = (BusType_t)in->type;
    out->Segment = in->segment;
    out->Bus = in->bus;
    out->Slot = in->slot;
    out->Function = in->function;
}

static void from_sys_device_usb(const struct sys_device_usb* in, UsbDevice_t* out)
{
    out->Base.Id = in->id;
    out->Base.ParentId = in->parent_id;
    out->Base.Length = sizeof(UsbDevice_t);
    out->Base.VendorId = in->identification.vendor_id;
    out->Base.ProductId = in->identification.product_id;
    out->Base.Class = in->identification.class;
    out->Base.Subclass = in->identification.subclass;
    from_sys_device_identification(&in->identification, &out->Base.Identification);

    out->DeviceContext.controller_device_id = in->controller_device_id;
    out->DeviceContext.controller_driver_id = in->controller_driver_id;
    out->DeviceContext.hub_device_id = in->hub_device_id;
    out->DeviceContext.hub_driver_id = in->hub_driver_id;
    out->DeviceContext.hub_address = in->hub_address;
    out->DeviceContext.port_address = in->port_address;
    out->DeviceContext.device_address = in->device_address;
    out->DeviceContext.configuration_length = in->configuration_length;
    out->DeviceContext.device_mps = in->device_mps;
    out->DeviceContext.speed = in->speed;
}

static Device_t*
from_sys_device_platform(
    _In_ const struct sys_device_platform* in)
{
    PlatformDevice_t* out;
    unsigned int i;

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
    out->Base.Length = sizeof(*out);
    out->Version = in->version;
    out->Pending = in->pending;
    out->FirmwareNode = in->firmware_node;
    out->CompatibleLength = in->compatibles_count;
    memcpy(out->Compatibles, in->compatibles, in->compatibles_count);
    out->RegisterCount = in->registers_count;
    out->InterruptCount = in->interrupts_count;
    for (i = 0; i < out->RegisterCount; i++) {
        out->Registers[i].Base = in->registers[i].base;
        out->Registers[i].Length = in->registers[i].length;
    }
    for (i = 0; i < out->InterruptCount; i++) {
        out->Interrupts[i].Controller = in->interrupts[i].controller;
        out->Interrupts[i].Number = in->interrupts[i].number;
        out->Interrupts[i].Type = in->interrupts[i].type;
    }
    if (!PlatformDeviceValidate(out)) {
        free(out);
        return NULL;
    }
    out->Base.Id = in->id;
    out->Base.ParentId = in->parent_id;
    out->Base.VendorId = in->identification.vendor_id;
    out->Base.ProductId = in->identification.product_id;
    out->Base.Class = in->identification.class;
    out->Base.Subclass = in->identification.subclass;
    from_sys_device_identification(&in->identification, &out->Base.Identification);
    return &out->Base;
}

// Copies one string of the protocol into a fixed-size field. NULL is an empty
// string. A string that does not fit is refused.
static int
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

static Device_t*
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
    out->Base.Length = sizeof(*out);
    out->Version = in->version;
    out->Status = in->status;
    out->Flags = in->flags;
    out->IdLength = in->ids_count;
    memcpy(out->Ids, in->ids, in->ids_count);
    if (!from_sys_device_acpi_string(in->uid, out->Uid, sizeof(out->Uid)) ||
        !from_sys_device_acpi_string(in->path, out->Path, sizeof(out->Path)) ||
        !AcpiDeviceValidate(out)) {
        free(out);
        return NULL;
    }
    out->Base.Id = in->id;
    out->Base.ParentId = in->parent_id;
    out->Base.VendorId = in->identification.vendor_id;
    out->Base.ProductId = in->identification.product_id;
    out->Base.Class = in->identification.class;
    out->Base.Subclass = in->identification.subclass;
    from_sys_device_identification(&in->identification, &out->Base.Identification);
    return &out->Base;
}

static Device_t* from_sys_device(const struct sys_device* in)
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

static void from_fs_setup_params(const struct ctt_fs_setup_params* in, struct VFSStorageParameters* out)
{
    switch (in->storage_type) {
        case CTT_FS_SETUP_PARAMS_STORAGE_DEVICE: {
            out->StorageType = VFSSTORAGE_TYPE_DEVICE;
            out->Storage.Device.DeviceID = in->storage.device.device_id;
            out->Storage.Device.DriverID = in->storage.device.driver_id;
        } break;
        case CTT_FS_SETUP_PARAMS_STORAGE_FILE: {
            out->StorageType = VFSSTORAGE_TYPE_FILE;
            out->Storage.File.HandleID = in->storage.file.id;
        } break;
        default: break;
    }
    out->Flags = in->flags;
    out->SectorStart.QuadPart = in->sector;
    out->SectorSize = 0;
}

static void to_fs_setup_params(const struct VFSStorageParameters* in, struct ctt_fs_setup_params* out)
{
    ctt_fs_setup_params_init(out);
    switch (in->StorageType) {
        case VFSSTORAGE_TYPE_DEVICE: {
            ctt_fs_setup_params_storage_set_fs_storage_device(out, &(struct ctt_fs_storage_device) {
                .device_id = in->Storage.Device.DeviceID,
                .driver_id = in->Storage.Device.DriverID
            });
        } break;
        case VFSSTORAGE_TYPE_FILE: {
            ctt_fs_setup_params_storage_set_fs_storage_file(out, &(struct ctt_fs_storage_file) {
                    .id = in->Storage.File.HandleID
            });
        } break;
        default: break;
    }
    out->flags = in->Flags;
    out->sector = in->SectorStart.QuadPart;
}

static void from_fsstat(const struct ctt_fsstat* in, struct VFSStatFS* out)
{
    out->Label = mstr_new_u8(in->label);
    out->BlockSize = in->block_size;
    out->BlocksPerSegment = in->blocks_per_segment;
    out->MaxFilenameLength = in->max_filename_length;
    out->SegmentsFree = in->segments_free;
    out->SegmentsTotal = in->segments_total;
}

static void to_fsstat(const struct VFSStatFS* in, struct ctt_fsstat* out)
{
    out->label = mstr_u8(in->Label);
    out->block_size = in->BlockSize;
    out->blocks_per_segment = in->BlocksPerSegment;
    out->max_filename_length = in->MaxFilenameLength;
    out->segments_free = in->SegmentsFree;
    out->segments_total = in->SegmentsTotal;
}

static enum USBTransferCode to_usbcode(enum ctt_usb_transfer_status status) {
    switch (status) {
        case CTT_USB_TRANSFER_STATUS_SUCCESS: return USBTRANSFERCODE_SUCCESS;
        case CTT_USB_TRANSFER_STATUS_CANCELLED: return USBTRANSFERCODE_CANCELLED;
        case CTT_USB_TRANSFER_STATUS_NOBANDWIDTH: return USBTRANSFERCODE_NOBANDWIDTH;
        case CTT_USB_TRANSFER_STATUS_STALL: return USBTRANSFERCODE_STALL;
        case CTT_USB_TRANSFER_STATUS_NORESPONSE: return USBTRANSFERCODE_NORESPONSE;
        case CTT_USB_TRANSFER_STATUS_DATATOGGLEMISMATCH: return USBTRANSFERCODE_DATATOGGLEMISMATCH;
        case CTT_USB_TRANSFER_STATUS_BUFFERERROR: return USBTRANSFERCODE_BUFFERERROR;
        case CTT_USB_TRANSFER_STATUS_NAK: return USBTRANSFERCODE_NAK;
        case CTT_USB_TRANSFER_STATUS_BABBLE: return USBTRANSFERCODE_BABBLE;
        default: return USBTRANSFERCODE_INVALID;
    }
}


static enum ctt_usb_transfer_status from_usbcode(enum USBTransferCode code) {
    switch (code) {
        case USBTRANSFERCODE_SUCCESS: return CTT_USB_TRANSFER_STATUS_SUCCESS;
        case USBTRANSFERCODE_CANCELLED: return CTT_USB_TRANSFER_STATUS_CANCELLED;
        case USBTRANSFERCODE_NOBANDWIDTH: return CTT_USB_TRANSFER_STATUS_NOBANDWIDTH;
        case USBTRANSFERCODE_STALL: return CTT_USB_TRANSFER_STATUS_STALL;
        case USBTRANSFERCODE_NORESPONSE: return CTT_USB_TRANSFER_STATUS_NORESPONSE;
        case USBTRANSFERCODE_DATATOGGLEMISMATCH: return CTT_USB_TRANSFER_STATUS_DATATOGGLEMISMATCH;
        case USBTRANSFERCODE_BUFFERERROR: return CTT_USB_TRANSFER_STATUS_BUFFERERROR;
        case USBTRANSFERCODE_BABBLE: return CTT_USB_TRANSFER_STATUS_BABBLE;
        default: return CTT_USB_TRANSFER_STATUS_NAK;
    }
}

#endif //!__DDK_CONVERT_H__
