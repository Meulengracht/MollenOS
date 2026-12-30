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
 * Builds the list of address ranges that a new PCI address must keep out of
 * (docs/pci-bar-assignment-design.md, "Ranges to keep out of"). See
 * kept-out-ranges.h.
 *
 * A window of a PCI root is not free space from end to end. Firmware can place
 * other things in it and name them somewhere else: in the memory map, in a
 * motherboard device or in an ACPI table. A PC also has fixed addresses that no
 * table names. The kernel only refuses RAM, so a BAR that is placed over such
 * registers would go unnoticed.
 */

#include <bus/pci/acpi-query.h>
#include <bus/pci/host-private.h>
#include <bus/pci/kept-out-ranges.h>
#include <ddk/firmware/acpi/tables.h>
#include <ddk/firmware/firmware.h>
#include <pci-mcfg.h>
#include <os/syslog.h>
#include <stdlib.h>
#include <string.h>

// The list starts with room for this many ranges and doubles when full.
#define __INITIAL_RANGES 32

static struct PciKeptOutRange* g_ranges;
static size_t                  g_rangeCount;
static size_t                  g_rangeCapacity;
static enum PciKeptOutState    g_state = PciKeptOutNotLoaded;

// Adds the range from base to limit. The last address is limit itself, so the
// largest range fits as well.
static oserr_t
__AddRange(
    _In_ int                   isPort,
    _In_ uint64_t              base,
    _In_ uint64_t              limit,
    _In_ enum PciKeptOutSource source,
    _In_ uint32_t              rootId)
{
    struct PciKeptOutRange* grown;
    size_t                  capacity;

    if (g_rangeCount == g_rangeCapacity) {
        capacity = g_rangeCapacity == 0 ? __INITIAL_RANGES : g_rangeCapacity * 2;
        grown = realloc(g_ranges, capacity * sizeof(struct PciKeptOutRange));
        if (grown == NULL) {
            return OS_EOOM;
        }
        g_ranges = grown;
        g_rangeCapacity = capacity;
    }

    g_ranges[g_rangeCount++] = (struct PciKeptOutRange) {
        .IsPort = isPort,
        .Base = base,
        .Limit = limit,
        .Source = source,
        .RootId = rootId
    };
    return OS_EOK;
}

// Adds a range that is given by its length. A range that would run past the
// last address ends there. A length of 0 is no range.
static oserr_t
__AddLength(
    _In_ int                   isPort,
    _In_ uint64_t              base,
    _In_ uint64_t              length,
    _In_ enum PciKeptOutSource source,
    _In_ uint32_t              rootId)
{
    if (length == 0) {
        return OS_EOK;
    }
    return __AddRange(isPort, base, length - 1 > UINT64_MAX - base ? UINT64_MAX : base + length - 1, source, rootId);
}

#if defined(__amd64__) || defined(__i386__)

// The I/O ports of a PCI root are ports of the CPU on a PC.
#define __HAS_PORTS 1

// The first 1 MiB. It holds the VGA memory at 0xA0000, option ROMs and the
// BIOS. Linux never gives out memory addresses here either (BIOS_END in
// pcibios_align_resource, arch/x86/pci/i386.c).
#define __LOW_MEMORY_LIMIT       0xFFFFFULL

// Where chipsets put the I/O APICs, the HPET, the TPM and the local APIC. The
// ACPI tables name most of them, but not all.
#define __FIXED_REGISTERS_BASE   0xFEC00000ULL
#define __FIXED_REGISTERS_LIMIT  0xFEEFFFFFULL

// The BIOS flash, the top 2 MiB below 4 GiB (BIOS_ROM_BASE in
// arch/x86/include/asm/e820/types.h of Linux).
#define __BIOS_FLASH_BASE        0xFFE00000ULL
#define __BIOS_FLASH_LIMIT       0xFFFFFFFFULL

// Ports below 0x1000 belong to the PC and its chipset (PCIBIOS_MIN_IO in
// arch/x86/include/asm/pci.h of Linux).
#define __LOW_PORTS_LIMIT        0xFFFULL

// The register window of an I/O APIC and of the HPET. Both are smaller, but the
// rest of the page is no place for another device.
#define __REGISTER_PAGE_LENGTH   0x1000ULL

// Bits 3:0 of the Size field of a DMAR hardware unit hold N, and the registers
// of the unit take 2^N pages of 4 KiB (kernel/arch/x86/iommu/dmar.c).
#define __VTD_SIZE_MASK          0x0FU

// Adds the I/O APICs of the MADT.
static oserr_t
__ReadIoApics(
    _In_ const ACPI_TABLE_HEADER* table)
{
    const ACPI_SUBTABLE_HEADER* entry;
    const ACPI_MADT_IO_APIC*    ioApic;
    uint32_t                    offset = sizeof(ACPI_TABLE_MADT);
    oserr_t                     status;

    if (table->Length < sizeof(ACPI_TABLE_MADT)) {
        return OS_EINVALPARAMS;
    }

    while (offset < table->Length) {
        entry = (const void*)((const uint8_t*)table + offset);
        if (table->Length - offset < sizeof(ACPI_SUBTABLE_HEADER) ||
            entry->Length < sizeof(ACPI_SUBTABLE_HEADER) || entry->Length > table->Length - offset) {
            return OS_EINVALPARAMS;
        }

        if (entry->Type == ACPI_MADT_TYPE_IO_APIC) {
            if (entry->Length < sizeof(ACPI_MADT_IO_APIC)) {
                return OS_EINVALPARAMS;
            }
            ioApic = (const void*)entry;
            status = __AddLength(0, ioApic->Address, __REGISTER_PAGE_LENGTH, PciKeptOutIoApic, 0);
            if (status != OS_EOK) {
                return status;
            }
        }
        offset += entry->Length;
    }
    return OS_EOK;
}

// Adds the timer of the HPET table.
static oserr_t
__ReadHpet(
    _In_ const ACPI_TABLE_HEADER* table)
{
    const ACPI_TABLE_HPET* hpet = (const void*)table;

    if (table->Length < sizeof(ACPI_TABLE_HPET)) {
        return OS_EINVALPARAMS;
    }
    if (hpet->Address.SpaceId != ACPI_ADR_SPACE_SYSTEM_MEMORY || hpet->Address.Address == 0) {
        return OS_EOK;
    }
    return __AddLength(0, hpet->Address.Address, __REGISTER_PAGE_LENGTH, PciKeptOutHpet, 0);
}

// Adds the registers of each VT-d unit of the DMAR.
static oserr_t
__ReadVtdUnits(
    _In_ const ACPI_TABLE_HEADER* table)
{
    const ACPI_DMAR_HEADER*        entry;
    const ACPI_DMAR_HARDWARE_UNIT* unit;
    uint32_t                       offset = sizeof(ACPI_TABLE_DMAR);
    oserr_t                        status;

    if (table->Length < sizeof(ACPI_TABLE_DMAR)) {
        return OS_EINVALPARAMS;
    }

    while (offset < table->Length) {
        entry = (const void*)((const uint8_t*)table + offset);
        if (table->Length - offset < sizeof(ACPI_DMAR_HEADER) ||
            entry->Length < sizeof(ACPI_DMAR_HEADER) || entry->Length > table->Length - offset) {
            return OS_EINVALPARAMS;
        }

        if (entry->Type == ACPI_DMAR_TYPE_HARDWARE_UNIT) {
            if (entry->Length < sizeof(ACPI_DMAR_HARDWARE_UNIT)) {
                return OS_EINVALPARAMS;
            }
            unit = (const void*)entry;
            status = __AddLength(0, unit->Address, __REGISTER_PAGE_LENGTH << (unit->Size & __VTD_SIZE_MASK),
                                 PciKeptOutIommu, 0);
            if (status != OS_EOK) {
                return status;
            }
        }
        offset += entry->Length;
    }
    return OS_EOK;
}

// Adds the addresses that are fixed on a PC and that no table names.
static oserr_t
__AddFixedRanges(void)
{
    oserr_t status;

    status = __AddRange(0, 0, __LOW_MEMORY_LIMIT, PciKeptOutLowMemory, 0);
    if (status != OS_EOK) {
        return status;
    }
    status = __AddRange(0, __FIXED_REGISTERS_BASE, __FIXED_REGISTERS_LIMIT, PciKeptOutRegisters, 0);
    if (status != OS_EOK) {
        return status;
    }
    status = __AddRange(0, __BIOS_FLASH_BASE, __BIOS_FLASH_LIMIT, PciKeptOutFlash, 0);
    if (status != OS_EOK) {
        return status;
    }
    return __AddRange(1, 0, __LOW_PORTS_LIMIT, PciKeptOutLowPorts, 0);
}

#else

// The CPU reaches the I/O ports of a PCI root through memory addresses here.
#define __HAS_PORTS 0

#endif

// Adds every configuration space window of the MCFG.
static oserr_t
__ReadEcam(
    _In_ const ACPI_TABLE_HEADER* table)
{
    const ACPI_MCFG_ALLOCATION* entries;
    size_t                      count;
    oserr_t                     status;

    status = PciValidateMcfg(table, table->Length);
    if (status == OS_ENOENT) {
        // The table lists no window.
        return OS_EOK;
    }
    if (status != OS_EOK) {
        return status;
    }

    entries = (const void*)((const uint8_t*)table + sizeof(ACPI_TABLE_MCFG));
    count = (table->Length - sizeof(ACPI_TABLE_MCFG)) / sizeof(ACPI_MCFG_ALLOCATION);
    for (size_t i = 0; i < count; i++) {
        // The address is that of bus 0, and each bus has 1 MiB. The table is
        // valid, so the last bus has a valid end address.
        status = __AddRange(
            0,
            entries[i].Address + ((uint64_t)entries[i].StartBusNumber << 20),
            entries[i].Address + ((((uint64_t)entries[i].EndBusNumber + 1) << 20) - 1),
            PciKeptOutEcam,
            0
        );
        if (status != OS_EOK) {
            return status;
        }
    }
    return OS_EOK;
}

/**
 * A firmware table that names ranges, and the function that reads it.
 */
struct __TableReader {
    const char* Signature;
    oserr_t   (*Read)(
        _In_ const ACPI_TABLE_HEADER* table);
};

static const struct __TableReader g_tableReaders[] = {
    { ACPI_SIG_MCFG, __ReadEcam },
#if __HAS_PORTS
    { ACPI_SIG_MADT, __ReadIoApics },
    { ACPI_SIG_HPET, __ReadHpet },
    { ACPI_SIG_DMAR, __ReadVtdUnits },
#endif
};

// Reads one table. A machine without the table is a normal answer.
static oserr_t
__ReadTable(
    _In_ const struct __TableReader* reader)
{
    ACPI_TABLE_HEADER* table = NULL;
    oserr_t            status;

    status = AcpiQueryTable(reader->Signature, &table);
    if (status == OS_ENOENT || status == OS_ENOTSUPPORTED) {
        return OS_EOK;
    }
    if (status != OS_EOK) {
        return status;
    }

    status = reader->Read(table);
    free(table);
    return status;
}

// Adds the ranges of the devices PNP0C01 and PNP0C02.
static oserr_t
__ReadMotherboard(void)
{
    struct AcpiPciQuery query = { .Type = AcpiPciQueryMotherboard };
    union AcpiPciResult result;
    oserr_t             status;

    for (query.Index = 0; ; query.Index++) {
        memset(&result, 0, sizeof(result));
        status = PciAcpiQuery(&query, &result);
        if (status == OS_ENOENT) {
            return OS_EOK;
        }
        if (status != OS_EOK) {
            return status;
        }

        // Without ports, no window of a root is made of ports, so a port range
        // can't lie in one.
        if (result.Window.Space == PciAddressIo && !__HAS_PORTS) {
            continue;
        }
        status = __AddLength(result.Window.Space == PciAddressIo, result.Window.PhysicalBase,
                             result.Window.Length, PciKeptOutMotherboard, 0);
        if (status != OS_EOK) {
            return status;
        }
    }
}

// Adds the entries of the firmware memory map that lie in one root window.
static oserr_t
__ReadMemoryMap(
    _In_ const struct PciAddressWindow* window)
{
    OSFirmwareMemoryRange_t range = { .Base = window->PhysicalBase, .Length = window->Length };
    OSFirmwareMemoryEntry_t entry;
    uint64_t                windowLimit = window->PhysicalBase + window->Length - 1;
    uint64_t                entryLimit;
    oserr_t                 status;

    for (;;) {
        status = FirmwareMemoryQuery(&range, &entry);
        if (status == OS_ENOENT) {
            return OS_EOK;
        }
        if (status != OS_EOK) {
            return status;
        }

        entryLimit = entry.Base + entry.Length - 1;
        status = __AddRange(
            0,
            entry.Base,
            entryLimit,
            entry.Type == OSFIRMWAREMEMORYENTRY_RESERVED ? PciKeptOutReserved : PciKeptOutRam,
            0
        );
        if (status != OS_EOK) {
            return status;
        }

        if (entryLimit >= windowLimit) {
            return OS_EOK;
        }
        range.Base = entryLimit + 1;
        range.Length = windowLimit - entryLimit;
    }
}

// Tells whether the CPU reaches a window of a root through I/O ports.
static int
__IsPortWindow(
    _In_ const struct PciAddressWindow* window)
{
    return window->Space == PciAddressIo && __HAS_PORTS;
}

// Adds the windows and the left out ranges of one root, and the memory map
// entries inside its windows. The two sources can fail on their own.
static void
__ReadRoot(
    _In_    const struct AcpiPciRoot* root,
    _InOut_ oserr_t*                  rootStatus,
    _InOut_ oserr_t*                  mapStatus)
{
    struct AcpiPciQuery query = { .Type = AcpiPciQueryWindow, .RootId = root->Id };
    union AcpiPciResult result;
    oserr_t             status;

    for (query.Index = 0; query.Index < root->WindowCount; query.Index++) {
        memset(&result, 0, sizeof(result));
        status = PciAcpiQuery(&query, &result);
        if (status != OS_EOK) {
            *rootStatus = status;
            return;
        }

        // Nobody knows where such a range lies. It would block every address of
        // the other roots, so a fault in this root would cost them as well.
        if (result.Window.Attributes & PCI_WINDOW_RANGE_UNKNOWN) {
            continue;
        }

        status = __AddLength(__IsPortWindow(&result.Window), result.Window.PhysicalBase, result.Window.Length,
                             PciKeptOutOtherRoot, root->Id);
        if (status != OS_EOK) {
            *rootStatus = status;
            return;
        }

        if ((result.Window.Attributes & PCI_WINDOW_LEFT_OUT) || __IsPortWindow(&result.Window)) {
            continue;
        }

        // One failure is enough to know that the map can't be used.
        if (*mapStatus == OS_EOK) {
            *mapStatus = __ReadMemoryMap(&result.Window);
        }
    }
}

// Reads every root. Both results are kept, and a later root that works does
// not hide an earlier failure.
static void
__ReadRoots(
    _InOut_ oserr_t* rootStatus,
    _InOut_ oserr_t* mapStatus)
{
    struct AcpiPciQuery query = { .Type = AcpiPciQueryRoot };
    union AcpiPciResult result;
    oserr_t             status;

    for (query.Index = 0; ; query.Index++) {
        memset(&result, 0, sizeof(result));
        status = PciAcpiQuery(&query, &result);
        if (status == OS_ENOENT) {
            return;
        }
        if (status != OS_EOK) {
            *rootStatus = status;
            return;
        }
        __ReadRoot(&result.Root, rootStatus, mapStatus);
    }
}

// Notes the result of one source. Each failure logs one line.
static void
__NoteSource(
    _In_ const char* name,
    _In_ oserr_t     status)
{
    if (status == OS_EOK) {
        return;
    }
    WARNING("pci: ranges to keep out of are not known: %s (%u)", name, status);
    g_state = PciKeptOutIncomplete;
}

enum PciKeptOutState
PciKeptOutRangesLoad(void)
{
    oserr_t rootStatus = OS_EOK;
    oserr_t mapStatus = OS_EOK;

    if (g_state != PciKeptOutNotLoaded) {
        return g_state;
    }
    g_state = PciKeptOutComplete;

#if __HAS_PORTS
    __NoteSource("fixed PC ranges", __AddFixedRanges());
#endif
    for (size_t i = 0; i < SIZEOF_ARRAY(g_tableReaders); i++) {
        __NoteSource(g_tableReaders[i].Signature, __ReadTable(&g_tableReaders[i]));
    }
    __NoteSource("motherboard devices", __ReadMotherboard());

    __ReadRoots(&rootStatus, &mapStatus);
    __NoteSource("PCI roots", rootStatus);
    __NoteSource("memory map", mapStatus);
    return g_state;
}

const struct PciKeptOutRange*
PciKeptOutRangeGet(
    _In_ size_t index)
{
    return index < g_rangeCount ? &g_ranges[index] : NULL;
}

const char*
PciKeptOutSourceName(
    _In_ enum PciKeptOutSource source)
{
    switch (source) {
        case PciKeptOutRam:         return "RAM";
        case PciKeptOutReserved:    return "reserved memory";
        case PciKeptOutMotherboard: return "motherboard";
        case PciKeptOutOtherRoot:   return "another PCI root";
        case PciKeptOutEcam:        return "PCI configuration";
        case PciKeptOutIoApic:      return "I/O APIC";
        case PciKeptOutHpet:        return "HPET";
        case PciKeptOutIommu:       return "VT-d";
        case PciKeptOutLowMemory:   return "low memory";
        case PciKeptOutRegisters:   return "fixed registers";
        case PciKeptOutFlash:       return "BIOS flash";
        case PciKeptOutLowPorts:    return "PC ports";
    }
    return "unknown";
}

enum PciKeptOutMatch
PciKeptOutRangeMatch(
    _In_  const PciHost_t*               host,
    _In_  const struct PciAddressWindow* window,
    _In_  const struct PciKeptOutRange*  range,
    _Out_ uint64_t*                      baseOut,
    _Out_ uint64_t*                      limitOut)
{
    uint64_t base = window->PhysicalBase;
    uint64_t limit = window->PhysicalBase + window->Length - 1;
    int      isPort = window->Space == PciAddressIo && host->IoResourcePolicy == PciIoResourcePorts;

    if (isPort != range->IsPort || range->Limit < base || range->Base > limit) {
        return PciKeptOutOutside;
    }

    if (range->Source == PciKeptOutOtherRoot && range->RootId == host->AcpiRootId) {
        return PciKeptOutOutside;
    }

    if ((range->Source == PciKeptOutReserved || range->Source == PciKeptOutMotherboard) &&
        range->Base <= base && range->Limit >= limit) {
        return PciKeptOutIgnored;
    }

    // The range is in CPU addresses, and a BAR holds a bus address. The part
    // inside the window has the same offset from its start on both sides.
    base = range->Base > base ? range->Base : base;
    limit = range->Limit < limit ? range->Limit : limit;
    *baseOut = base - window->PhysicalBase + window->BusBase;
    *limitOut = limit - window->PhysicalBase + window->BusBase;
    return PciKeptOutBlocks;
}
