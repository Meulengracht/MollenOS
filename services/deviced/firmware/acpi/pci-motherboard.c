/**
 * Copyright, Philip Meulengracht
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
 * The ranges of the motherboard devices of the ACPI namespace (PNP0C01 and
 * PNP0C02). See pci.h.
 *
 * Firmware uses these two IDs to name addresses that are in use but belong to
 * no other device, such as registers of the chipset. Some of them lie inside
 * the windows of a PCI root, and often nothing else describes them. deviced
 * must not place a PCI device there.
 *
 * The list only says where not to place something, so a range is better too
 * large than too small. A fault costs one descriptor or one device, with one
 * log line.
 */

#include <firmware/acpi/pci.h>
#include <os/syslog.h>
#include <stdlib.h>
#include <string.h>

// Longest namespace path of a device that is logged, with the ending zero.
#define __MOTHERBOARD_PATH_LENGTH 128

// The list starts with room for this many ranges and doubles when full.
#define __INITIAL_RANGES 16

/**
 * The device whose _CRS is read. Status is AE_OK, or AE_NO_MEMORY once the
 * list could not grow, which ends the scan.
 */
struct __MotherboardDevice {
    char        Path[__MOTHERBOARD_PATH_LENGTH];
    ACPI_STATUS Status;
};

static struct PciAddressWindow* g_ranges;
static uint32_t                 g_rangeCount;
static uint32_t                 g_rangeCapacity;
static oserr_t                  g_rangeStatus = OS_ENOENT;

// Adds the range from base to last. The addresses are those of the CPU.
static void
__AddRange(
    _InOut_ struct __MotherboardDevice* device,
    _In_    int                         io,
    _In_    uint64_t                    base,
    _In_    uint64_t                    last)
{
    struct PciAddressWindow* range;
    void*                    grown;
    uint32_t                 capacity;
    uint32_t                 memorySpace = last > UINT32_MAX ? PciAddressMemory64 : PciAddressMemory32;

    if (g_rangeCount == g_rangeCapacity) {
        capacity = g_rangeCapacity == 0 ? __INITIAL_RANGES : g_rangeCapacity * 2;
        grown = realloc(g_ranges, (size_t)capacity * sizeof(struct PciAddressWindow));
        if (grown == NULL) {
            ERROR("ACPI PCI: no memory for the ranges of %s", device->Path);
            device->Status = AE_NO_MEMORY;
            return;
        }
        g_ranges = grown;
        g_rangeCapacity = capacity;
    }

    range = &g_ranges[g_rangeCount++];
    memset(range, 0, sizeof(struct PciAddressWindow));
    range->Space = io ? PciAddressIo : memorySpace;
    range->BusBase = base;
    range->PhysicalBase = base;
    range->Length = last - base;

    // The whole 64-bit range has 2^64 bytes, which does not fit, so it counts
    // one byte less.
    if (range->Length != UINT64_MAX) {
        range->Length++;
    }
}

// Adds a range that is given by its first address and its length. A length of
// 0 means that firmware does not use the descriptor. A range that would run
// past the last address ends there.
static void
__AddFixedRange(
    _InOut_ struct __MotherboardDevice* device,
    _In_    int                         io,
    _In_    uint64_t                    base,
    _In_    uint64_t                    length)
{
    if (length == 0) {
        return;
    }
    __AddRange(device, io, base, length - 1 > UINT64_MAX - base ? UINT64_MAX : base + length - 1);
}

// Adds the range of an address descriptor. Its length and its maximum can
// disagree in faulty firmware. The larger range counts then.
static void
__AddAddressRange(
    _InOut_ struct __MotherboardDevice*          device,
    _In_    UINT8                                resourceType,
    _In_    const ACPI_ADDRESS64_ATTRIBUTE*      address)
{
    uint64_t base = address->Minimum;
    uint64_t length = address->AddressLength;

    if (resourceType != ACPI_MEMORY_RANGE && resourceType != ACPI_IO_RANGE) {
        return;
    }

    // A length of 0 stays 0 here, and __AddFixedRange passes it over.
    if (address->Maximum > base && address->Maximum - base > length - 1) {
        length = address->Maximum - base;
        length = length == UINT64_MAX ? length : length + 1;
    }
    __AddFixedRange(device, resourceType == ACPI_IO_RANGE, base + address->TranslationOffset, length);
}

// Reads one descriptor of _CRS. The consumer bit of an address descriptor is
// not used, as firmware sets it inconsistently. Linux does the same
// (pnpacpi_allocated_resource in drivers/pnp/pnpacpi/rsparser.c).
static ACPI_STATUS
__MotherboardResource(
    _In_ ACPI_RESOURCE* resource,
    _In_ void*          context)
{
    struct __MotherboardDevice* device = context;
    ACPI_RESOURCE_ADDRESS64     address;
    ACPI_STATUS                 status;

    switch (resource->Type) {
        case ACPI_RESOURCE_TYPE_IO:
            __AddFixedRange(device, 1, resource->Data.Io.Minimum, resource->Data.Io.AddressLength);
            break;
        case ACPI_RESOURCE_TYPE_FIXED_IO:
            __AddFixedRange(device, 1, resource->Data.FixedIo.Address, resource->Data.FixedIo.AddressLength);
            break;
        case ACPI_RESOURCE_TYPE_MEMORY24:
            // This descriptor holds bits 8 to 23 of the address and length.
            __AddFixedRange(device, 0, (uint64_t)resource->Data.Memory24.Minimum << 8,
                            (uint64_t)resource->Data.Memory24.AddressLength << 8);
            break;
        case ACPI_RESOURCE_TYPE_MEMORY32:
            __AddFixedRange(device, 0, resource->Data.Memory32.Minimum, resource->Data.Memory32.AddressLength);
            break;
        case ACPI_RESOURCE_TYPE_FIXED_MEMORY32:
            __AddFixedRange(device, 0, resource->Data.FixedMemory32.Address,
                            resource->Data.FixedMemory32.AddressLength);
            break;
        case ACPI_RESOURCE_TYPE_ADDRESS16:
        case ACPI_RESOURCE_TYPE_ADDRESS32:
        case ACPI_RESOURCE_TYPE_ADDRESS64:
            status = AcpiResourceToAddress64(resource, &address);
            if (ACPI_FAILURE(status)) {
                WARNING("ACPI PCI: an address range of %s is not known, its descriptor could not be read: %s",
                        device->Path, AcpiFormatException(status));
                break;
            }
            __AddAddressRange(device, address.ResourceType, &address.Address);
            break;
        case ACPI_RESOURCE_TYPE_EXTENDED_ADDRESS64:
            __AddAddressRange(device, resource->Data.ExtAddress64.ResourceType,
                              &resource->Data.ExtAddress64.Address);
            break;
        default:
            // Interrupts, DMA channels and the end of the list name no address.
            break;
    }
    return device->Status;
}

// Reads the ranges of one motherboard device. A device that fails costs its
// own ranges only.
static ACPI_STATUS
__ReadMotherboardDevice(
    _In_ ACPI_HANDLE handle,
    _In_ UINT32      level,
    _In_ void*       context,
    _In_ void**      result)
{
    struct __MotherboardDevice device = { .Status = AE_OK };
    ACPI_BUFFER                path = { sizeof(device.Path), &device.Path[0] };
    ACPI_BUFFER                resources = { ACPI_ALLOCATE_BUFFER, NULL };
    ACPI_HANDLE                object;
    ACPI_STATUS                status;

    (void)level;
    (void)context;
    (void)result;

    // A device without _CRS uses no addresses. This is checked first, as a
    // method that fails can also answer AE_NOT_FOUND.
    status = AcpiGetHandle(handle, "_CRS", &object);
    if (ACPI_FAILURE(status)) {
        return AE_OK;
    }

    status = AcpiGetName(handle, ACPI_FULL_PATHNAME, &path);
    if (ACPI_FAILURE(status)) {
        strcpy(device.Path, "(no name)");
    }

    status = AcpiGetCurrentResources(handle, &resources);
    if (ACPI_FAILURE(status)) {
        WARNING("ACPI PCI: the address ranges of %s are not known, _CRS failed: %s",
                device.Path, AcpiFormatException(status));
        return status == AE_NO_MEMORY ? status : AE_OK;
    }

    status = AcpiWalkResourceBuffer(&resources, __MotherboardResource, &device);
    AcpiOsFree(resources.Pointer);
    if (ACPI_FAILURE(status) && status != AE_NO_MEMORY) {
        WARNING("ACPI PCI: some address ranges of %s are not known, reading _CRS failed: %s",
                device.Path, AcpiFormatException(status));
        return AE_OK;
    }
    return status;
}

void
AcpiPciReadMotherboard(void)
{
    static char* ids[] = { "PNP0C01", "PNP0C02" };
    ACPI_STATUS  status;

    // With an ID, AcpiGetDevices looks at _HID and _CID of every device, and
    // runs _STA only for a match. A device that _STA hides is passed over. A
    // device with both IDs is read twice, which does no harm.
    for (size_t i = 0; i < SIZEOF_ARRAY(ids); i++) {
        status = AcpiGetDevices(ids[i], __ReadMotherboardDevice, NULL, NULL);
        if (ACPI_FAILURE(status)) {
            ERROR("ACPI PCI: the list of motherboard ranges is rejected at %s: %s", ids[i], AcpiFormatException(status));
            free(g_ranges);
            g_ranges = NULL;
            g_rangeCount = 0;
            g_rangeCapacity = 0;
            g_rangeStatus = status == AE_NO_MEMORY ? OS_EOOM : OS_EUNKNOWN;
            return;
        }
    }
    g_rangeStatus = OS_EOK;
}

oserr_t
AcpiPciMotherboardRange(
    _In_  uint32_t                 index,
    _Out_ struct PciAddressWindow* range)
{
    if (g_rangeStatus != OS_EOK) {
        return g_rangeStatus;
    }
    if (index >= g_rangeCount) {
        return OS_ENOENT;
    }
    *range = g_ranges[index];
    return OS_EOK;
}
