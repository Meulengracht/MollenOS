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
 * Decoder of the ACPI DMAR table (dmar.h). The layouts are those of the Intel
 * VT-d specification, chapter 8, as ACPICA declares them in actbl1.h. No
 * ACPICA code is called.
 *
 * Decoding runs in three passes over the bytes:
 * 1. The header: size, signature, length, checksum and address width.
 * 2. The entries, in table order. Hardware unit and reserved memory entries
 *    are checked and copied with their device entries. Other types are
 *    skipped.
 * 3. The rules between units: register windows, INCLUDE_PCI_ALL units and
 *    devices that two units name. These need every unit, so they run last.
 */

#define __MODULE "DMAR"

#include <firmware/acpi/tables.h>
#include <debug.h>
#include <dma/iommu/backend.h>
#include <string.h>

#include "dmar.h"

// ACPICA declares the DMAR structures packed (actbl1.h), and none of them
// ends in a placeholder for a list. So their sizes are the sizes of the fixed
// fields in the specification, and the code below uses sizeof() for them.
_Static_assert(sizeof(ACPI_TABLE_DMAR) == 48, "DMAR header is 48 bytes");
_Static_assert(sizeof(ACPI_DMAR_HEADER) == 4, "DMAR entry header is 4 bytes");
_Static_assert(sizeof(ACPI_DMAR_HARDWARE_UNIT) == 16, "hardware unit fields are 16 bytes");
_Static_assert(sizeof(ACPI_DMAR_RESERVED_MEMORY) == 24, "reserved memory fields are 24 bytes");
_Static_assert(sizeof(ACPI_DMAR_DEVICE_SCOPE) == 6, "device entry fields are 6 bytes");
_Static_assert(sizeof(ACPI_DMAR_PCI_PATH) == 2, "a path step is 2 bytes");

// dmar.h keeps the type codes and the flag of the table without including
// ACPICA. These checks keep both in step with actbl1.h.
_Static_assert(X86_DMAR_UNIT_INCLUDE_PCI_ALL == ACPI_DMAR_INCLUDE_ALL, "INCLUDE_PCI_ALL flag");
_Static_assert((int)X86DmarDeviceEndpoint == (int)ACPI_DMAR_SCOPE_TYPE_ENDPOINT, "endpoint type code");
_Static_assert((int)X86DmarDeviceBridge == (int)ACPI_DMAR_SCOPE_TYPE_BRIDGE, "bridge type code");
_Static_assert((int)X86DmarDeviceIoApic == (int)ACPI_DMAR_SCOPE_TYPE_IOAPIC, "I/O APIC type code");
_Static_assert((int)X86DmarDeviceHpet == (int)ACPI_DMAR_SCOPE_TYPE_HPET, "HPET type code");
_Static_assert((int)X86DmarDeviceNamespace == (int)ACPI_DMAR_SCOPE_TYPE_NAMESPACE, "namespace type code");

// VT-d describes register windows and reserved memory in 4 KiB pages.
#define __DMAR_PAGE_SIZE 0x1000ULL

// Bits 3:0 of the Size field of a hardware unit entry hold N, and the
// register window is 2^N pages. Tables written before the field existed
// have zero there, which is one page.
#define __DMAR_UNIT_SIZE_MASK 0x0FU

// The host address width the decoder accepts, in bits. Fewer bits than a page
// offset can't address memory at all, and an address has at most 64 bits.
#define __DMAR_MIN_ADDRESS_WIDTH 12U
#define __DMAR_MAX_ADDRESS_WIDTH 64U

// The highest PCI device and function numbers.
#define __PCI_MAX_DEVICE   31U
#define __PCI_MAX_FUNCTION 7U

/**
 * @brief Gives a short name for an entry type that the decoder skips.
 *
 * @param type The type field of the entry.
 * @return A constant string for the log.
 */
static const char*
__SkippedTypeName(
    _In_ uint16_t type)
{
    switch (type) {
        case ACPI_DMAR_TYPE_ROOT_ATS:          return "ATSR";
        case ACPI_DMAR_TYPE_HARDWARE_AFFINITY: return "RHSA";
        case ACPI_DMAR_TYPE_NAMESPACE:         return "ANDD";
        case ACPI_DMAR_TYPE_SATC:              return "SATC";
        case ACPI_DMAR_TYPE_SIDP:              return "SIDP";
        default:                               return "unknown";
    }
}

/**
 * @brief Whether a device entry names a PCI device (an endpoint or a bridge).
 * Only these take part in the lookup and in the check for devices that two
 * units name.
 *
 * @param device The device entry.
 * @return true for an endpoint or bridge entry.
 */
static bool
__IsPciDevice(
    _In_ const X86DmarDevice_t* device)
{
    return device->Type == X86DmarDeviceEndpoint || device->Type == X86DmarDeviceBridge;
}

/**
 * @brief Whether a device entry names the device at startBus and path.
 *
 * An endpoint entry names exactly the device at its own path. A bridge entry
 * names the bridge and every device below it, which are the paths that start
 * with the bridge's path. Other entry types name no PCI device.
 *
 * @param device     The device entry.
 * @param startBus   The bus of the first step of the path.
 * @param path       The path steps.
 * @param pathLength The number of path steps.
 * @return true when the entry names the device.
 */
static bool
__NamesDevice(
    _In_ const X86DmarDevice_t*   device,
    _In_ uint8_t                  startBus,
    _In_ const X86DmarPathStep_t* path,
    _In_ uint32_t                 pathLength)
{
    if (device->StartBus != startBus) {
        return false;
    }

    if (device->Type == X86DmarDeviceEndpoint) {
        if (device->PathLength != pathLength) {
            return false;
        }
    } else if (device->Type == X86DmarDeviceBridge) {
        if (device->PathLength > pathLength) {
            return false;
        }
    } else {
        return false;
    }

    for (uint32_t i = 0; i < device->PathLength; i++) {
        if (device->Path[i].Device != path[i].Device ||
            device->Path[i].Function != path[i].Function) {
            return false;
        }
    }
    return true;
}

/**
 * @brief Whether one of the device entries of a unit or of a reserved memory
 * entry names the device at startBus and path.
 *
 * @param catalogue   The catalogue that holds the device entries.
 * @param firstDevice The index of the first device entry.
 * @param deviceCount The number of device entries.
 * @param startBus    The bus of the first step of the path.
 * @param path        The path steps.
 * @param pathLength  The number of path steps.
 * @return true when at least one of the entries names the device.
 */
static bool
__AnyNamesDevice(
    _In_ const X86DmarCatalogue_t* catalogue,
    _In_ uint32_t                  firstDevice,
    _In_ uint32_t                  deviceCount,
    _In_ uint8_t                   startBus,
    _In_ const X86DmarPathStep_t*  path,
    _In_ uint32_t                  pathLength)
{
    for (uint32_t i = 0; i < deviceCount; i++) {
        if (__NamesDevice(&catalogue->Devices[firstDevice + i], startBus, path, pathLength)) {
            return true;
        }
    }
    return false;
}

/**
 * @brief Reads the device entries that follow the fixed fields of a hardware
 * unit or reserved memory entry, and adds them to the catalogue.
 *
 * Each device entry has 6 bytes of fixed fields followed by its path, 2 bytes
 * for each step. The entries must fill the bytes up to end exactly. A device
 * entry of a reserved type is skipped with a warning, as a later version of
 * the specification may define it.
 *
 * @param catalogue The catalogue to add the device entries to.
 * @param table     The table bytes.
 * @param offset    Table offset of the first device entry.
 * @param end       Table offset of the first byte after the holding entry.
 * @param firstOut  Receives the index of the first added device entry.
 * @param countOut  Receives the number of added device entries.
 * @return OS_EOK, OS_EINVALPARAMS for a malformed device entry, or
 *         OS_ENOTSUPPORTED when the entries do not fit the limits.
 */
static oserr_t
__ReadDevices(
    _InOut_ X86DmarCatalogue_t* catalogue,
    _In_    const uint8_t*      table,
    _In_    uint32_t            offset,
    _In_    uint32_t            end,
    _Out_   uint32_t*           firstOut,
    _Out_   uint32_t*           countOut)
{
    *firstOut = catalogue->DeviceCount;
    *countOut = 0;

    while (offset < end) {
        const ACPI_DMAR_DEVICE_SCOPE* scope;
        const ACPI_DMAR_PCI_PATH*     steps;
        X86DmarDevice_t*              device;
        uint32_t                      remaining = end - offset;
        uint32_t                      pathLength;

        if (remaining < sizeof(ACPI_DMAR_DEVICE_SCOPE)) {
            ERROR("DMAR: device entry at offset %u is cut off, %u bytes are left", offset, remaining);
            return OS_EINVALPARAMS;
        }

        // The length covers the fixed fields and the path. A path needs at
        // least one step to name a device, and every step is 2 bytes.
        scope = (const void*)(table + offset);
        if (scope->Length < sizeof(ACPI_DMAR_DEVICE_SCOPE) + sizeof(ACPI_DMAR_PCI_PATH) ||
            scope->Length > remaining ||
            (scope->Length - sizeof(ACPI_DMAR_DEVICE_SCOPE)) % sizeof(ACPI_DMAR_PCI_PATH) != 0) {
            ERROR("DMAR: device entry at offset %u has length %u, %u bytes are left in its entry",
                  offset, scope->Length, remaining);
            return OS_EINVALPARAMS;
        }

        if (scope->EntryType < ACPI_DMAR_SCOPE_TYPE_ENDPOINT ||
            scope->EntryType > ACPI_DMAR_SCOPE_TYPE_NAMESPACE) {
            WARNING("DMAR: skipped device entry at offset %u of reserved type %u",
                    offset, scope->EntryType);
            offset += scope->Length;
            continue;
        }

        pathLength = (uint32_t)((scope->Length - sizeof(ACPI_DMAR_DEVICE_SCOPE)) / sizeof(ACPI_DMAR_PCI_PATH));
        if (pathLength > X86_DMAR_MAX_PATH) {
            ERROR("DMAR: device entry at offset %u has %u path steps, the limit is %u",
                  offset, pathLength, X86_DMAR_MAX_PATH);
            return OS_ENOTSUPPORTED;
        }
        if (catalogue->DeviceCount == X86_DMAR_MAX_DEVICES) {
            ERROR("DMAR: device entry at offset %u is past the limit of %u device entries",
                  offset, X86_DMAR_MAX_DEVICES);
            return OS_ENOTSUPPORTED;
        }

        // The record is only counted once its path is checked. A refused
        // table clears the whole catalogue in any case.
        device = &catalogue->Devices[catalogue->DeviceCount];
        device->Type = (enum X86DmarDeviceType)scope->EntryType;
        device->EnumerationID = scope->EnumerationId;
        device->StartBus = scope->Bus;
        device->PathLength = (uint8_t)pathLength;

        steps = (const void*)(table + offset + sizeof(ACPI_DMAR_DEVICE_SCOPE));
        for (uint32_t i = 0; i < pathLength; i++) {
            if (steps[i].Device > __PCI_MAX_DEVICE || steps[i].Function > __PCI_MAX_FUNCTION) {
                ERROR("DMAR: device entry at offset %u has path step %u of device %u function %u",
                      offset, i, steps[i].Device, steps[i].Function);
                return OS_EINVALPARAMS;
            }
            device->Path[i].Device = steps[i].Device;
            device->Path[i].Function = steps[i].Function;
        }

        catalogue->DeviceCount++;
        (*countOut)++;
        offset += scope->Length;
    }
    return OS_EOK;
}

/**
 * @brief Reads one hardware unit entry and its device entries.
 *
 * @param catalogue The catalogue to add the unit to.
 * @param table     The table bytes.
 * @param offset    Table offset of the entry.
 * @param length    Length of the entry. The entry header was checked, so the
 *                  entry lies inside the table.
 * @return OS_EOK, OS_EINVALPARAMS for a malformed entry, or OS_ENOTSUPPORTED
 *         when the entry does not fit the limits.
 */
static oserr_t
__ReadUnit(
    _InOut_ X86DmarCatalogue_t* catalogue,
    _In_    const uint8_t*      table,
    _In_    uint32_t            offset,
    _In_    uint32_t            length)
{
    const ACPI_DMAR_HARDWARE_UNIT* entry = (const void*)(table + offset);
    X86DmarUnit_t*                 unit;
    uint64_t                       registerLength;
    oserr_t                        status;

    if (length < sizeof(ACPI_DMAR_HARDWARE_UNIT)) {
        ERROR("DMAR: hardware unit entry at offset %u has length %u, its fields need %u bytes",
              offset, length, (uint32_t)sizeof(ACPI_DMAR_HARDWARE_UNIT));
        return OS_EINVALPARAMS;
    }

    if (catalogue->UnitCount == X86_DMAR_MAX_UNITS) {
        ERROR("DMAR: hardware unit entry at offset %u is past the limit of %u units",
              offset, X86_DMAR_MAX_UNITS);
        return OS_ENOTSUPPORTED;
    }

    // The registers of a unit start on a page of their own. Zero is never a
    // valid register address.
    registerLength = __DMAR_PAGE_SIZE << (entry->Size & __DMAR_UNIT_SIZE_MASK);
    if (entry->Address == 0 || (entry->Address & (__DMAR_PAGE_SIZE - 1)) != 0 ||
        registerLength - 1 > UINT64_MAX - entry->Address) {
        ERROR("DMAR: hardware unit entry at offset %u has register window 0x%llx (0x%llx bytes)",
              offset, (unsigned long long)entry->Address, (unsigned long long)registerLength);
        return OS_EINVALPARAMS;
    }

    unit = &catalogue->Units[catalogue->UnitCount];
    unit->Flags = entry->Flags;
    unit->Segment = entry->Segment;
    unit->RegisterBase = entry->Address;
    unit->RegisterLength = registerLength;
    status = __ReadDevices(
        catalogue,
        table,
        offset + (uint32_t)sizeof(ACPI_DMAR_HARDWARE_UNIT),
        offset + length,
        &unit->FirstDevice,
        &unit->DeviceCount
    );
    if (status != OS_EOK) {
        return status;
    }

    DEBUG("DMAR: unit %u at 0x%llx (0x%llx bytes), segment %u, flags 0x%x, %u device entries",
          catalogue->UnitCount, (unsigned long long)unit->RegisterBase,
          (unsigned long long)unit->RegisterLength, unit->Segment, unit->Flags, unit->DeviceCount);
    catalogue->UnitCount++;
    return OS_EOK;
}

/**
 * @brief Reads one reserved memory entry and its device entries.
 *
 * @param catalogue The catalogue to add the entry to.
 * @param table     The table bytes.
 * @param offset    Table offset of the entry.
 * @param length    Length of the entry. The entry header was checked, so the
 *                  entry lies inside the table.
 * @return OS_EOK, OS_EINVALPARAMS for a malformed entry, or OS_ENOTSUPPORTED
 *         when the entry does not fit the limits.
 */
static oserr_t
__ReadReservedMemory(
    _InOut_ X86DmarCatalogue_t* catalogue,
    _In_    const uint8_t*      table,
    _In_    uint32_t            offset,
    _In_    uint32_t            length)
{
    const ACPI_DMAR_RESERVED_MEMORY* entry = (const void*)(table + offset);
    X86DmarReservedMemory_t*         memory;
    oserr_t                          status;

    if (length < sizeof(ACPI_DMAR_RESERVED_MEMORY)) {
        ERROR("DMAR: reserved memory entry at offset %u has length %u, its fields need %u bytes",
              offset, length, (uint32_t)sizeof(ACPI_DMAR_RESERVED_MEMORY));
        return OS_EINVALPARAMS;
    }

    if (catalogue->ReservedMemoryCount == X86_DMAR_MAX_RESERVED_MEMORY) {
        ERROR("DMAR: reserved memory entry at offset %u is past the limit of %u entries",
              offset, X86_DMAR_MAX_RESERVED_MEMORY);
        return OS_ENOTSUPPORTED;
    }

    // The range starts on a page and ends on the last byte of a page. The end
    // is the last byte, not the first byte after the range. With both ends
    // on page edges, an end below the base is the only way for the range to
    // be empty.
    if ((entry->BaseAddress & (__DMAR_PAGE_SIZE - 1)) != 0 ||
        (entry->EndAddress & (__DMAR_PAGE_SIZE - 1)) != __DMAR_PAGE_SIZE - 1 ||
        entry->EndAddress < entry->BaseAddress) {
        ERROR("DMAR: reserved memory entry at offset %u has range 0x%llx to 0x%llx",
              offset, (unsigned long long)entry->BaseAddress, (unsigned long long)entry->EndAddress);
        return OS_EINVALPARAMS;
    }

    memory = &catalogue->ReservedMemory[catalogue->ReservedMemoryCount];
    memory->Segment = entry->Segment;
    memory->Base = entry->BaseAddress;
    memory->End = entry->EndAddress;
    status = __ReadDevices(
        catalogue,
        table,
        offset + (uint32_t)sizeof(ACPI_DMAR_RESERVED_MEMORY),
        offset + length,
        &memory->FirstDevice,
        &memory->DeviceCount
    );
    if (status != OS_EOK) {
        return status;
    }

    DEBUG("DMAR: reserved memory 0x%llx to 0x%llx, segment %u, %u device entries",
          (unsigned long long)memory->Base, (unsigned long long)memory->End,
          memory->Segment, memory->DeviceCount);
    catalogue->ReservedMemoryCount++;
    return OS_EOK;
}

/**
 * @brief Checks the table header and keeps its address width and flags.
 *
 * @param catalogue The catalogue to fill.
 * @param table     The table bytes.
 * @param length    The number of table bytes.
 * @return OS_EOK, or OS_EINVALPARAMS when the header is wrong.
 */
static oserr_t
__ReadHeader(
    _InOut_ X86DmarCatalogue_t* catalogue,
    _In_    const uint8_t*      table,
    _In_    size_t              length)
{
    const ACPI_TABLE_DMAR* dmar = (const void*)table;
    uint8_t                checksum = 0;
    uint32_t               width;

    if (length < sizeof(ACPI_TABLE_DMAR)) {
        ERROR("DMAR: table of %llu bytes is shorter than its %u byte header",
              (unsigned long long)length, (uint32_t)sizeof(ACPI_TABLE_DMAR));
        return OS_EINVALPARAMS;
    }

    if (memcmp(dmar->Header.Signature, ACPI_SIG_DMAR, ACPI_NAMESEG_SIZE) != 0) {
        ERROR("DMAR: table signature is not DMAR");
        return OS_EINVALPARAMS;
    }

    // The table must end where its own length says. Bytes after that are not
    // part of the table, and a table that claims more bytes than it has
    // would be read past its end.
    if (dmar->Header.Length != length) {
        ERROR("DMAR: table length field is %u, the table has %llu bytes",
              dmar->Header.Length, (unsigned long long)length);
        return OS_EINVALPARAMS;
    }

    // The kernel's table reader keeps a table with a wrong checksum and only
    // warns. The DMAR table decides which devices are translated, so a
    // damaged one is refused here.
    for (size_t i = 0; i < length; i++) {
        checksum = (uint8_t)(checksum + table[i]);
    }
    if (checksum != 0) {
        ERROR("DMAR: table checksum is wrong, the bytes sum to 0x%x", checksum);
        return OS_EINVALPARAMS;
    }

    // The width field holds the number of address bits minus one.
    width = (uint32_t)dmar->Width + 1;
    if (width < __DMAR_MIN_ADDRESS_WIDTH || width > __DMAR_MAX_ADDRESS_WIDTH) {
        ERROR("DMAR: host address width of %u bits is outside %u to %u",
              width, __DMAR_MIN_ADDRESS_WIDTH, __DMAR_MAX_ADDRESS_WIDTH);
        return OS_EINVALPARAMS;
    }

    catalogue->HostAddressWidth = (uint8_t)width;
    catalogue->Flags = dmar->Flags;
    return OS_EOK;
}

/**
 * @brief Walks the entries after the header in table order.
 *
 * Every entry starts with a 2 byte type and a 2 byte length that covers the
 * whole entry. The entries must fill the table exactly.
 *
 * @param catalogue The catalogue to fill.
 * @param table     The table bytes.
 * @param length    The number of table bytes. The header check made sure it
 *                  equals the 32-bit length field.
 * @return OS_EOK, OS_EINVALPARAMS for a malformed entry, or OS_ENOTSUPPORTED
 *         when the entries do not fit the limits.
 */
static oserr_t
__ReadEntries(
    _InOut_ X86DmarCatalogue_t* catalogue,
    _In_    const uint8_t*      table,
    _In_    uint32_t            length)
{
    uint32_t offset = sizeof(ACPI_TABLE_DMAR);
    oserr_t  status;

    while (offset < length) {
        const ACPI_DMAR_HEADER* header;
        uint32_t                remaining = length - offset;

        if (remaining < sizeof(ACPI_DMAR_HEADER)) {
            ERROR("DMAR: entry at offset %u is cut off, %u bytes are left", offset, remaining);
            return OS_EINVALPARAMS;
        }

        // A length of zero would never move on to the next entry.
        header = (const void*)(table + offset);
        if (header->Length < sizeof(ACPI_DMAR_HEADER) || header->Length > remaining) {
            ERROR("DMAR: entry at offset %u has length %u, %u bytes are left in the table",
                  offset, header->Length, remaining);
            return OS_EINVALPARAMS;
        }

        switch (header->Type) {
            case ACPI_DMAR_TYPE_HARDWARE_UNIT:
                status = __ReadUnit(catalogue, table, offset, header->Length);
                break;
            case ACPI_DMAR_TYPE_RESERVED_MEMORY:
                status = __ReadReservedMemory(catalogue, table, offset, header->Length);
                break;
            default:
                DEBUG("DMAR: skipped %s entry (type %u) at offset %u, %u bytes",
                      __SkippedTypeName(header->Type), header->Type, offset, header->Length);
                status = OS_EOK;
                break;
        }
        if (status != OS_EOK) {
            return status;
        }
        offset += header->Length;
    }
    return OS_EOK;
}

/**
 * @brief Checks that two units of the same segment do not name the same PCI
 * device. Otherwise the lookup would have two answers for that device.
 *
 * @param catalogue The catalogue.
 * @param first     Index of one unit.
 * @param second    Index of the other unit.
 * @return OS_EOK, or OS_EINVALPARAMS when a device is named by both.
 */
static oserr_t
__CheckSharedDevices(
    _In_ const X86DmarCatalogue_t* catalogue,
    _In_ uint32_t                  first,
    _In_ uint32_t                  second)
{
    const X86DmarUnit_t* a = &catalogue->Units[first];
    const X86DmarUnit_t* b = &catalogue->Units[second];

    for (uint32_t i = 0; i < a->DeviceCount; i++) {
        const X86DmarDevice_t* left = &catalogue->Devices[a->FirstDevice + i];

        if (!__IsPciDevice(left)) {
            continue;
        }

        for (uint32_t j = 0; j < b->DeviceCount; j++) {
            const X86DmarDevice_t* right = &catalogue->Devices[b->FirstDevice + j];

            if (!__IsPciDevice(right)) {
                continue;
            }

            // A bridge entry names everything below it, so check both ways.
            if (__NamesDevice(left, right->StartBus, right->Path, right->PathLength) ||
                __NamesDevice(right, left->StartBus, left->Path, left->PathLength)) {
                ERROR("DMAR: units %u and %u both name the device on bus 0x%x at %02x.%x "
                      "(%u and %u path steps)",
                      first, second, left->StartBus, left->Path[0].Device, left->Path[0].Function,
                      left->PathLength, right->PathLength);
                return OS_EINVALPARAMS;
            }
        }
    }
    return OS_EOK;
}

/**
 * @brief Checks the rules between units, once every unit is read.
 *
 * - Two register windows must not overlap. Writing one unit's registers would
 *   change the other unit.
 * - A segment has at most one INCLUDE_PCI_ALL unit, as only one unit can be
 *   the answer for the devices no unit names.
 * - Two units of a segment must not name the same PCI device.
 *
 * @param catalogue The catalogue with every unit read.
 * @return OS_EOK, or OS_EINVALPARAMS when a rule is broken.
 */
static oserr_t
__CheckUnits(
    _In_ const X86DmarCatalogue_t* catalogue)
{
    oserr_t status;

    for (uint32_t i = 0; i < catalogue->UnitCount; i++) {
        const X86DmarUnit_t* unit = &catalogue->Units[i];
        uint64_t             unitLast = unit->RegisterBase + (unit->RegisterLength - 1);

        for (uint32_t j = 0; j < i; j++) {
            const X86DmarUnit_t* other = &catalogue->Units[j];
            uint64_t             otherLast = other->RegisterBase + (other->RegisterLength - 1);

            if (unit->RegisterBase <= otherLast && other->RegisterBase <= unitLast) {
                ERROR("DMAR: units %u and %u have overlapping register windows at 0x%llx and 0x%llx",
                      j, i, (unsigned long long)other->RegisterBase, (unsigned long long)unit->RegisterBase);
                return OS_EINVALPARAMS;
            }

            if (unit->Segment != other->Segment) {
                continue;
            }

            if ((unit->Flags & X86_DMAR_UNIT_INCLUDE_PCI_ALL) != 0 &&
                (other->Flags & X86_DMAR_UNIT_INCLUDE_PCI_ALL) != 0) {
                ERROR("DMAR: units %u and %u both have INCLUDE_PCI_ALL for segment %u",
                      j, i, unit->Segment);
                return OS_EINVALPARAMS;
            }

            status = __CheckSharedDevices(catalogue, j, i);
            if (status != OS_EOK) {
                return status;
            }
        }
    }
    return OS_EOK;
}

oserr_t
X86DmarDecode(
    _In_  const void*         table,
    _In_  size_t              length,
    _Out_ X86DmarCatalogue_t* catalogue)
{
    oserr_t status;

    if (catalogue == NULL) {
        return OS_EINVALPARAMS;
    }

    memset(catalogue, 0, sizeof(*catalogue));
    if (table == NULL) {
        return OS_EINVALPARAMS;
    }

    status = __ReadHeader(catalogue, table, length);
    if (status != OS_EOK) {
        goto refused;
    }

    // The header check made sure that length equals the 32-bit length field.
    status = __ReadEntries(catalogue, table, (uint32_t)length);
    if (status != OS_EOK) {
        goto refused;
    }

    status = __CheckUnits(catalogue);
    if (status != OS_EOK) {
        goto refused;
    }

    catalogue->State = X86DmarCatalogueDecoded;
    DEBUG("DMAR: host address width %u bits, flags 0x%x, %u units, %u reserved memory entries, "
          "%u device entries",
          catalogue->HostAddressWidth, catalogue->Flags, catalogue->UnitCount,
          catalogue->ReservedMemoryCount, catalogue->DeviceCount);
    return OS_EOK;

refused:
    // Each refusal has logged its reason. Clear what was filled so far, so
    // the caller can't use part of a table.
    memset(catalogue, 0, sizeof(*catalogue));
    return status;
}

oserr_t
X86DmarRead(
    _Out_ X86DmarCatalogue_t* catalogue)
{
    const ACPI_TABLE_HEADER* header;
    oserr_t                  status;

    if (catalogue == NULL) {
        return OS_EINVALPARAMS;
    }

    memset(catalogue, 0, sizeof(*catalogue));
    status = AcpiTableFind(ACPI_SIG_DMAR, 0, &header);
    if (status == OS_ENOENT) {
        // No VT-d described. The normal case on most machines.
        return status;
    } else if (status != OS_EOK) {
        ERROR("X86DmarRead: finding the DMAR table failed: %u", status);
        return status;
    }

    // The table reader maps each table for the length in its header and
    // skips tables shorter than a header, so these bytes can be read.
    status = X86DmarDecode(header, header->Length, catalogue);
    if (status != OS_EOK) {
        // X86DmarDecode logged the reason.
        return status;
    }
    return OS_EOK;
}

oserr_t
X86DmarFindUnit(
    _In_  const X86DmarCatalogue_t* catalogue,
    _In_  uint16_t                  segment,
    _In_  uint8_t                   startBus,
    _In_  const X86DmarPathStep_t*  path,
    _In_  uint32_t                  pathLength,
    _Out_ uint32_t*                 unitIndexOut)
{
    if (catalogue == NULL || path == NULL || pathLength == 0 || unitIndexOut == NULL ||
        catalogue->State != X86DmarCatalogueDecoded) {
        return OS_EINVALPARAMS;
    }

    // The decoder made sure that at most one unit of a segment names a
    // device, so the first unit found is the only one.
    for (uint32_t i = 0; i < catalogue->UnitCount; i++) {
        const X86DmarUnit_t* unit = &catalogue->Units[i];

        if (unit->Segment != segment) {
            continue;
        }

        if (__AnyNamesDevice(catalogue, unit->FirstDevice, unit->DeviceCount, startBus, path, pathLength)) {
            *unitIndexOut = i;
            return OS_EOK;
        }
    }

    // No unit names the device. The INCLUDE_PCI_ALL unit of the segment
    // serves it, if there is one. The decoder allows one per segment.
    for (uint32_t i = 0; i < catalogue->UnitCount; i++) {
        const X86DmarUnit_t* unit = &catalogue->Units[i];

        if (unit->Segment == segment && (unit->Flags & X86_DMAR_UNIT_INCLUDE_PCI_ALL) != 0) {
            *unitIndexOut = i;
            return OS_EOK;
        }
    }
    return OS_ENOENT;
}

oserr_t
X86DmarFindReservedMemory(
    _In_  const X86DmarCatalogue_t*     catalogue,
    _In_  uint16_t                      segment,
    _In_  uint8_t                       startBus,
    _In_  const X86DmarPathStep_t*      path,
    _In_  uint32_t                      pathLength,
    _Out_ struct DMAIOMMUReservedRange* ranges,
    _In_  uint32_t                      capacity,
    _Out_ uint32_t*                     countOut)
{
    uint32_t count = 0;

    if (catalogue == NULL || path == NULL || pathLength == 0 || ranges == NULL || countOut == NULL ||
        catalogue->State != X86DmarCatalogueDecoded) {
        return OS_EINVALPARAMS;
    }

    for (uint32_t i = 0; i < catalogue->ReservedMemoryCount; i++) {
        const X86DmarReservedMemory_t* memory = &catalogue->ReservedMemory[i];

        if (memory->Segment != segment ||
            !__AnyNamesDevice(catalogue, memory->FirstDevice, memory->DeviceCount, startBus, path, pathLength)) {
            continue;
        }

        if (count == capacity) {
            return OS_ENOTSUPPORTED;
        }
        ranges[count].First = memory->Base;
        ranges[count].Last = memory->End;
        count++;
    }

    *countOut = count;
    return OS_EOK;
}

oserr_t
X86DmarMatchReservedMemory(
    _In_ const X86DmarCatalogue_t* catalogue,
    _In_ uint32_t                  memoryIndex,
    _In_ uint32_t                  unitIndex)
{
    const X86DmarReservedMemory_t* memory;
    uint32_t                       foundIndex;
    oserr_t                        status;

    if (catalogue == NULL || catalogue->State != X86DmarCatalogueDecoded ||
        memoryIndex >= catalogue->ReservedMemoryCount || unitIndex >= catalogue->UnitCount) {
        return OS_EINVALPARAMS;
    }

    memory = &catalogue->ReservedMemory[memoryIndex];
    for (uint32_t i = 0; i < memory->DeviceCount; i++) {
        const X86DmarDevice_t* device = &catalogue->Devices[memory->FirstDevice + i];

        if (!__IsPciDevice(device)) {
            continue;
        }

        status = X86DmarFindUnit(
            catalogue,
            memory->Segment,
            device->StartBus,
            device->Path,
            device->PathLength,
            &foundIndex
        );
        if (status == OS_ENOENT) {
            // No unit serves this device, so its memory needs nothing
            // from any unit.
            continue;
        } else if (status != OS_EOK) {
            ERROR("X86DmarMatchReservedMemory: finding the unit of a device of reserved memory "
                  "entry %u failed: %u", memoryIndex, status);
            return status;
        }

        if (foundIndex == unitIndex) {
            return OS_EOK;
        }
    }
    return OS_ENOENT;
}

oserr_t
X86DmarCountReservedMemory(
    _In_  const X86DmarCatalogue_t* catalogue,
    _In_  uint32_t                  unitIndex,
    _Out_ uint32_t*                 countOut)
{
    uint32_t count = 0;
    oserr_t  status;

    if (catalogue == NULL || countOut == NULL ||
        catalogue->State != X86DmarCatalogueDecoded || unitIndex >= catalogue->UnitCount) {
        return OS_EINVALPARAMS;
    }

    for (uint32_t i = 0; i < catalogue->ReservedMemoryCount; i++) {
        status = X86DmarMatchReservedMemory(catalogue, i, unitIndex);
        if (status == OS_ENOENT) {
            continue;
        } else if (status != OS_EOK) {
            ERROR("X86DmarCountReservedMemory: matching reserved memory entry %u failed: %u", i, status);
            return status;
        }
        count++;
    }

    *countOut = count;
    return OS_EOK;
}

oserr_t
X86DmarCountNamespaceDevices(
    _In_  const X86DmarCatalogue_t* catalogue,
    _In_  uint32_t                  unitIndex,
    _Out_ uint32_t*                 countOut)
{
    const X86DmarUnit_t* unit;
    uint32_t             count = 0;

    if (catalogue == NULL || countOut == NULL ||
        catalogue->State != X86DmarCatalogueDecoded || unitIndex >= catalogue->UnitCount) {
        return OS_EINVALPARAMS;
    }

    unit = &catalogue->Units[unitIndex];
    for (uint32_t i = 0; i < unit->DeviceCount; i++) {
        if (catalogue->Devices[unit->FirstDevice + i].Type == X86DmarDeviceNamespace) {
            count++;
        }
    }

    *countOut = count;
    return OS_EOK;
}
