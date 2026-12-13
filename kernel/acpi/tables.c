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
 * The kernel's ACPI table reader (docs/acpi-device-bus-design.md, D2). See
 * firmware/acpi/tables.h.
 *
 * What the reader accepts follows ACPICA's table manager (tbutils.c,
 * tbinstal.c, tbdata.c, tbfadt.c), as firmware that boots with ACPICA must
 * keep booting:
 * - A bad checksum, in the root table or in any other table, is a warning.
 *   The table is kept.
 * - A zero entry in the XSDT or RSDT is skipped without a log line.
 * - The XSDT is used when the RSDP is revision 2 or newer and names one.
 *   Otherwise the RSDT is used.
 * - A table whose header can't be mapped is skipped with a warning.
 * - A table that is byte for byte the same as an earlier one is skipped. Two
 *   entries for the same address are the usual case.
 * - The DSDT and FACS that an FADT points to are added after that FADT.
 * Where the reader differs:
 * - An entry above the physical address range (an XSDT entry above 4 GiB on
 *   i386) is skipped with a warning. ACPICA cuts the address down to 32 bits,
 *   which points at other memory.
 * - A table whose length is shorter than a table header is skipped with a
 *   warning. ACPICA keeps such a table if its length isn't zero, and a reader
 *   of the header would read past the table.
 */

#define __MODULE "ACPI"

#include <firmware/acpi/tables.h>
#include <arch/acpi.h>
#include <arch/mmu.h>
#include <debug.h>
#include <heap.h>
#include <machine.h>
#include <memoryspace.h>
#include <string.h>
#include <vboot/uefi.h>

// Byte counts of the two RSDP layouts. The checksum of ACPI 1.0 covers the
// first 20 bytes. From revision 2 the extended checksum covers all 36.
#define __RSDP_V1_LENGTH ACPI_RSDP_CHECKSUM_LENGTH
#define __RSDP_V2_LENGTH ACPI_RSDP_XCHECKSUM_LENGTH

// The RSDT lists 32-bit addresses, the XSDT 64-bit addresses. Both lists
// follow a standard table header.
#define __RSDT_ENTRY_SIZE 4U
#define __XSDT_ENTRY_SIZE 8U

// The largest bit width a generic address structure can hold. ACPICA gives a
// 32-bit FADT register block that is longer than this the largest value.
#define __GAS_BIT_WIDTH_MAXIMUM 255U

// Where the reader is in its one-time setup.
enum __AcpiTablesState {
    __AcpiTablesNotRead,
    __AcpiTablesReady,
    __AcpiTablesFailed
};

// Whether the firmware gave an FADT that the copy was made from.
enum __AcpiFadtState {
    __AcpiFadtMissing,
    __AcpiFadtCopied
};

// One table the reader found.
struct __AcpiTableRecord {
    char                     Signature[ACPI_NAMESEG_SIZE];
    uint64_t                 Physical;
    uint32_t                 Length;
    const ACPI_TABLE_HEADER* Table;
};

// One 32-bit register block of the FADT and the 64-bit block that replaces
// it. Both are offsets into ACPI_TABLE_FADT.
struct __FadtRegisterBlock {
    const char* Name;
    size_t      Address64;
    size_t      Address32;
    size_t      Length;
};

static const struct __FadtRegisterBlock g_fadtRegisterBlocks[] = {
    { "Pm1aEventBlock",   offsetof(ACPI_TABLE_FADT, XPm1aEventBlock),   offsetof(ACPI_TABLE_FADT, Pm1aEventBlock),
      offsetof(ACPI_TABLE_FADT, Pm1EventLength) },
    { "Pm1bEventBlock",   offsetof(ACPI_TABLE_FADT, XPm1bEventBlock),   offsetof(ACPI_TABLE_FADT, Pm1bEventBlock),
      offsetof(ACPI_TABLE_FADT, Pm1EventLength) },
    { "Pm1aControlBlock", offsetof(ACPI_TABLE_FADT, XPm1aControlBlock), offsetof(ACPI_TABLE_FADT, Pm1aControlBlock),
      offsetof(ACPI_TABLE_FADT, Pm1ControlLength) },
    { "Pm1bControlBlock", offsetof(ACPI_TABLE_FADT, XPm1bControlBlock), offsetof(ACPI_TABLE_FADT, Pm1bControlBlock),
      offsetof(ACPI_TABLE_FADT, Pm1ControlLength) },
    { "Pm2ControlBlock",  offsetof(ACPI_TABLE_FADT, XPm2ControlBlock),  offsetof(ACPI_TABLE_FADT, Pm2ControlBlock),
      offsetof(ACPI_TABLE_FADT, Pm2ControlLength) },
    { "PmTimerBlock",     offsetof(ACPI_TABLE_FADT, XPmTimerBlock),     offsetof(ACPI_TABLE_FADT, PmTimerBlock),
      offsetof(ACPI_TABLE_FADT, PmTimerLength) },
    { "Gpe0Block",        offsetof(ACPI_TABLE_FADT, XGpe0Block),        offsetof(ACPI_TABLE_FADT, Gpe0Block),
      offsetof(ACPI_TABLE_FADT, Gpe0BlockLength) },
    { "Gpe1Block",        offsetof(ACPI_TABLE_FADT, XGpe1Block),        offsetof(ACPI_TABLE_FADT, Gpe1Block),
      offsetof(ACPI_TABLE_FADT, Gpe1BlockLength) }
};

// The reader's state. It is written once by AcpiTablesInitialize, before
// the other CPUs start, and only read after that.
static struct {
    enum __AcpiTablesState    State;
    uint64_t                  RootPointer;
    struct __AcpiTableRecord* Records;
    uint32_t                  Count;
    uint32_t                  Capacity;
    uint32_t                  Skipped;
    enum __AcpiFadtState      FadtState;
    ACPI_TABLE_FADT           Fadt;
} g_acpiTables = { 0 };

static __EFI_GUID g_acpi2Guid = EFI_ACPI_20_TABLE_GUID;
static __EFI_GUID g_acpi1Guid = ACPI_TABLE_GUID;

static uint8_t
__Checksum(
    _In_ const void* data,
    _In_ size_t      length)
{
    const uint8_t* bytes = data;
    uint8_t        sum = 0;

    for (size_t i = 0; i < length; i++) {
        sum = (uint8_t)(sum + bytes[i]);
    }
    return sum;
}

oserr_t
AcpiTableMapPhysical(
    _In_  uint64_t     physical,
    _In_  size_t       length,
    _Out_ const void** mappingOut)
{
    size_t                              pageSize = GetMemorySpacePageSize();
    size_t                              offset = (size_t)(physical % pageSize);
    size_t                              mappedLength;
    uint64_t                            pageStart;
    struct FirmwareMemoryClassification classification;
    vaddr_t                             address;
    oserr_t                             status;

    // Check the range against the physical address type before rounding. On
    // i386 paddr_t is 32 bits wide and a table address may be 64 bits.
    if (length == 0 || physical > (paddr_t)-1 || length - 1 > (paddr_t)-1 - physical) {
        return OS_EINVALPARAMS;
    }
    if (length > SIZE_MAX - offset || length + offset > SIZE_MAX - (pageSize - 1)) {
        return OS_EINVALPARAMS;
    }

    mappedLength = (length + offset + pageSize - 1) & ~(pageSize - 1);
    pageStart = physical - offset;
    if (mappedLength - 1 > (paddr_t)-1 - pageStart) {
        return OS_EINVALPARAMS;
    }

    // The classifier picks the cache setting the kernel already uses for this
    // memory. Tables live in firmware RAM, NVS or plain RAM depending on the
    // firmware, and all of them are read here.
    status = ArchFirmwareClassifyMemory(pageStart, mappedLength, &classification);
    if (status != OS_EOK) {
        return status;
    }

    // PERSISTENT keeps an unmap from freeing pages that belong to firmware.
    status = MemorySpaceMap(
        GetDomainMemorySpace(),
        &(struct MemorySpaceMapOptions) {
            .PhysicalStart = (paddr_t)pageStart,
            .Length = mappedLength,
            .Flags = MAPPING_COMMIT | MAPPING_PERSISTENT | classification.MappingFlags,
            .PlacementFlags = MAPPING_PHYSICAL_CONTIGUOUS | MAPPING_VIRTUAL_GLOBAL
        },
        &address
    );
    if (status != OS_EOK) {
        return status;
    }
    *mappingOut = (const void*)(address + offset);
    return OS_EOK;
}

void
AcpiTableUnmapPhysical(
    _In_ const void* mapping,
    _In_ size_t      length)
{
    size_t  pageSize = GetMemorySpacePageSize();
    vaddr_t address = (vaddr_t)mapping;
    size_t  offset = address % pageSize;
    size_t  mappedLength;
    oserr_t status;

    mappedLength = (length + offset + pageSize - 1) & ~(pageSize - 1);
    status = MemorySpaceUnmap(GetDomainMemorySpace(), address - offset, mappedLength);
    if (status != OS_EOK) {
        ERROR("ACPI: removing the mapping at 0x%llx failed: %u", (unsigned long long)address, status);
    }
}

oserr_t
AcpiTableCheckRootPointer(
    _In_ const void* candidate,
    _In_ size_t      readable)
{
    const ACPI_TABLE_RSDP* rsdp = candidate;

    if (readable < __RSDP_V1_LENGTH || memcmp(rsdp->Signature, ACPI_SIG_RSDP, sizeof(rsdp->Signature))) {
        return OS_ENOENT;
    }
    if (__Checksum(rsdp, __RSDP_V1_LENGTH) != 0) {
        return OS_EINVALPARAMS;
    }

    // Revision 2 added the 64-bit XSDT address and a checksum over all of it.
    if (rsdp->Revision >= 2) {
        if (readable < __RSDP_V2_LENGTH) {
            return OS_ENOENT;
        }
        if (__Checksum(rsdp, __RSDP_V2_LENGTH) != 0) {
            return OS_EINVALPARAMS;
        }
    }
    return OS_EOK;
}

// Looks up one UEFI configuration table entry and checks that it points at
// an RSDP signature. Only the 8 signature bytes are mapped: firmware may put
// the RSDP at the very end of its allocation.
static uint64_t
__CheckConfigurationTable(
    _In_ __EFI_GUID guid)
{
    const void* signature;
    uint64_t    physical;
    int         matches;
    oserr_t     status;

    physical = (uint64_t)(uintptr_t)__LocateGuidInConfigurationTable(
        (__EFI_CONFIGURATION_TABLE*)(uintptr_t)GetMachine()->BootInformation.ConfigurationTable,
        GetMachine()->BootInformation.ConfigurationTableCount,
        guid
    );
    if (physical == 0) {
        return 0;
    }

    status = AcpiTableMapPhysical(physical, sizeof(ACPI_SIG_RSDP) - 1, &signature);
    if (status != OS_EOK) {
        WARNING("ACPI: the RSDP at 0x%llx from the UEFI configuration table can't be mapped: %u",
                (unsigned long long)physical, status);
        return 0;
    }
    matches = !memcmp(signature, ACPI_SIG_RSDP, sizeof(ACPI_SIG_RSDP) - 1);
    AcpiTableUnmapPhysical(signature, sizeof(ACPI_SIG_RSDP) - 1);
    if (!matches) {
        WARNING("ACPI: the UEFI configuration table names 0x%llx, which holds no RSDP signature",
                (unsigned long long)physical);
        return 0;
    }
    return physical;
}

// The loader passes the UEFI configuration table. The ACPI 2.0 entry is
// preferred over the ACPI 1.0 one. Without either, the architecture searches
// for the RSDP itself (the BIOS areas on x86).
static oserr_t
__FindRootPointer(
    _Out_ uint64_t* physicalOut)
{
    uint64_t physical = 0;
    oserr_t  status;

    if (GetMachine()->BootInformation.ConfigurationTable) {
        physical = __CheckConfigurationTable(g_acpi2Guid);
        if (physical == 0) {
            physical = __CheckConfigurationTable(g_acpi1Guid);
        }
        if (physical != 0) {
            *physicalOut = physical;
            return OS_EOK;
        }
    }

    status = ArchAcpiSearchRootPointer(physicalOut);
    if (status != OS_EOK && status != OS_ENOENT) {
        ERROR("ACPI: searching for the RSDP failed: %u", status);
    }
    return status;
}

static oserr_t
__AddRecord(
    _In_ const ACPI_TABLE_HEADER* table,
    _In_ uint64_t                 physical)
{
    struct __AcpiTableRecord* records;
    uint32_t                  capacity;

    if (g_acpiTables.Count == g_acpiTables.Capacity) {
        capacity = g_acpiTables.Capacity == 0 ? 32 : g_acpiTables.Capacity * 2;
        records = kmalloc(sizeof(struct __AcpiTableRecord) * capacity);
        if (records == NULL) {
            return OS_EOOM;
        }
        if (g_acpiTables.Count != 0) {
            memcpy(records, g_acpiTables.Records, sizeof(struct __AcpiTableRecord) * g_acpiTables.Count);
        }
        kfree(g_acpiTables.Records);
        g_acpiTables.Records = records;
        g_acpiTables.Capacity = capacity;
    }

    records = &g_acpiTables.Records[g_acpiTables.Count++];
    memcpy(records->Signature, table->Signature, ACPI_NAMESEG_SIZE);
    records->Physical = physical;
    records->Length = table->Length;
    records->Table = table;
    return OS_EOK;
}

static int
__IsDuplicate(
    _In_ const ACPI_TABLE_HEADER* table)
{
    for (uint32_t i = 0; i < g_acpiTables.Count; i++) {
        if (g_acpiTables.Records[i].Length == table->Length &&
            !memcmp(g_acpiTables.Records[i].Table, table, table->Length)) {
            return 1;
        }
    }
    return 0;
}

// Picks the 64-bit address over the 32-bit one, as ACPICA does without its
// AcpiGbl_Use32BitFadtAddresses override.
static uint64_t
__SelectAddress(
    _In_ const char* name,
    _In_ uint32_t    address32,
    _In_ uint64_t    address64)
{
    if (address64 == 0) {
        return address32;
    }
    if (address32 != 0 && address64 != address32) {
        WARNING("ACPI: FADT %s has 32-bit address 0x%x and 64-bit address 0x%llx, using the 64-bit one",
                name, address32, (unsigned long long)address64);
    }
    return address64;
}

// Makes the kernel's FADT copy from one FADT. See AcpiTableGetFadt for the
// rules, which are those of ACPICA's AcpiTbCreateLocalFadt and
// AcpiTbConvertFadt.
static void
__CopyFadt(
    _In_ const ACPI_TABLE_HEADER* table)
{
    ACPI_TABLE_FADT* fadt = &g_acpiTables.Fadt;
    size_t           length = table->Length;

    if (length > sizeof(ACPI_TABLE_FADT)) {
        WARNING("ACPI: FADT revision %u is %u bytes, longer than the %u bytes the kernel knows, using the first %u",
                table->Revision, (unsigned int)length, (unsigned int)sizeof(ACPI_TABLE_FADT),
                (unsigned int)sizeof(ACPI_TABLE_FADT));
        length = sizeof(ACPI_TABLE_FADT);
    }
    memset(fadt, 0, sizeof(ACPI_TABLE_FADT));
    memcpy(fadt, table, length);
    g_acpiTables.FadtState = __AcpiFadtCopied;

    // ACPI 1.0 FADTs often carry values in fields that ACPI 1.0 reserves.
    // The revision field is not reliable here, only the length is.
    if (fadt->Header.Length <= ACPI_FADT_V2_SIZE) {
        fadt->PreferredProfile = 0;
        fadt->PstateControl = 0;
        fadt->CstControl = 0;
        fadt->BootFlags = 0;
    }
    fadt->Header.Length = sizeof(ACPI_TABLE_FADT);
    fadt->XDsdt = __SelectAddress("DSDT", fadt->Dsdt, fadt->XDsdt);

    // A hardware-reduced FADT has no fixed register blocks.
    if (fadt->Flags & ACPI_FADT_HW_REDUCED) {
        return;
    }

    // The 32-bit fields are I/O port addresses. Fill each 64-bit block that
    // is zero from them, so later code only reads the 64-bit blocks.
    for (size_t i = 0; i < SIZEOF_ARRAY(g_fadtRegisterBlocks); i++) {
        const struct __FadtRegisterBlock* block = &g_fadtRegisterBlocks[i];
        ACPI_GENERIC_ADDRESS*             address64 = (ACPI_GENERIC_ADDRESS*)((uint8_t*)fadt + block->Address64);
        uint32_t                          address32;
        uint64_t                          current;
        uint8_t                           byteLength;

        memcpy(&address32, (uint8_t*)fadt + block->Address32, sizeof(address32));
        byteLength = *((uint8_t*)fadt + block->Length);
        memcpy(&current, &address64->Address, sizeof(current));
        if (address32 == 0) {
            continue;
        }
        if (current != 0) {
            if (current != address32) {
                WARNING("ACPI: FADT %s has 32-bit address 0x%x and 64-bit address 0x%llx, using the 64-bit one",
                        block->Name, address32, (unsigned long long)current);
            }
            continue;
        }

        current = address32;
        memcpy(&address64->Address, &current, sizeof(current));
        address64->SpaceId = ACPI_ADR_SPACE_SYSTEM_IO;
        address64->BitWidth = byteLength > __GAS_BIT_WIDTH_MAXIMUM / 8 ?
            __GAS_BIT_WIDTH_MAXIMUM : (uint8_t)(byteLength * 8);
        address64->BitOffset = 0;
        address64->AccessWidth = 0;
    }
}

static void __AddFadtTables(void);

// Maps one table, checks it and adds it to the list. A table that can't be
// used is counted as skipped and logged. The function never fails the whole
// read, as ACPICA's AcpiTbParseRootTable doesn't either.
static void
__AddTable(
    _In_ uint64_t    physical,
    _In_ const char* source)
{
    const ACPI_TABLE_HEADER* header;
    const ACPI_TABLE_HEADER* table;
    uint32_t                 length;
    char                     signature[ACPI_NAMESEG_SIZE];
    uint8_t                  sum;
    oserr_t                  status;

    if (physical > (paddr_t)-1) {
        WARNING("ACPI: %s lists a table at 0x%llx, above the physical address range, skipped",
                source, (unsigned long long)physical);
        g_acpiTables.Skipped++;
        return;
    }

    // Map the header first to learn the length.
    status = AcpiTableMapPhysical(physical, sizeof(ACPI_TABLE_HEADER), (const void**)&header);
    if (status != OS_EOK) {
        WARNING("ACPI: the table header at 0x%llx from the %s can't be mapped (%u), skipped",
                (unsigned long long)physical, source, status);
        g_acpiTables.Skipped++;
        return;
    }
    length = header->Length;
    memcpy(signature, header->Signature, ACPI_NAMESEG_SIZE);
    AcpiTableUnmapPhysical(header, sizeof(ACPI_TABLE_HEADER));

    if (length < sizeof(ACPI_TABLE_HEADER)) {
        WARNING("ACPI: table %.4s at 0x%llx is %u bytes, shorter than a table header, skipped",
                signature, (unsigned long long)physical, length);
        g_acpiTables.Skipped++;
        return;
    }

    status = AcpiTableMapPhysical(physical, length, (const void**)&table);
    if (status != OS_EOK) {
        WARNING("ACPI: table %.4s at 0x%llx (%u bytes) can't be mapped (%u), skipped",
                signature, (unsigned long long)physical, length, status);
        g_acpiTables.Skipped++;
        return;
    }

    // ACPICA only warns about a bad checksum, so the table is kept. The FACS
    // and S3PT have no checksum.
    if (memcmp(signature, ACPI_SIG_FACS, ACPI_NAMESEG_SIZE) && memcmp(signature, ACPI_SIG_S3PT, ACPI_NAMESEG_SIZE)) {
        sum = __Checksum(table, length);
        if (sum != 0) {
            WARNING("ACPI: table %.4s at 0x%llx has checksum 0x%02x, it should be 0x%02x, kept",
                    signature, (unsigned long long)physical, table->Checksum,
                    (uint8_t)(table->Checksum - sum));
        }
    }

    if (__IsDuplicate(table)) {
        DEBUG("ACPI: table %.4s at 0x%llx is the same as an earlier one, skipped",
              signature, (unsigned long long)physical);
        AcpiTableUnmapPhysical(table, length);
        return;
    }

    status = __AddRecord(table, physical);
    if (status != OS_EOK) {
        ERROR("ACPI: no memory to keep table %.4s at 0x%llx, skipped", signature, (unsigned long long)physical);
        AcpiTableUnmapPhysical(table, length);
        g_acpiTables.Skipped++;
        return;
    }
    DEBUG("ACPI: %.4s 0x%llx %u bytes, revision %u", signature, (unsigned long long)physical, length,
          table->Revision);

    // The FADT names the DSDT and the FACS. They are added right after it.
    if (!memcmp(signature, ACPI_SIG_FADT, ACPI_NAMESEG_SIZE)) {
        __CopyFadt(table);
        __AddFadtTables();
    }
}

// The order is ACPICA's: the DSDT, then the FACS from the 32-bit field, then
// the FACS from the 64-bit field. A FACS that both fields name is the same
// table and is only kept once.
static void
__AddFadtTables(void)
{
    const ACPI_TABLE_FADT* fadt = &g_acpiTables.Fadt;

    if (fadt->XDsdt != 0) {
        __AddTable(fadt->XDsdt, "FADT");
    } else {
        WARNING("ACPI: the FADT names no DSDT");
    }
    if (fadt->Facs != 0) {
        __AddTable(fadt->Facs, "FADT");
    }
    if (fadt->XFacs != 0) {
        __AddTable(fadt->XFacs, "FADT");
    }
}

// Reads the XSDT or RSDT and adds every table it lists.
static oserr_t
__ReadRootTable(
    _In_ uint64_t rsdpPhysical)
{
    const ACPI_TABLE_RSDP*   rsdp;
    const ACPI_TABLE_HEADER* header;
    const uint8_t*           entries;
    const char*              name;
    uint64_t                 rootPhysical;
    uint32_t                 entrySize;
    uint32_t                 length;
    uint32_t                 count;
    uint8_t                  sum;
    oserr_t                  status;

    status = AcpiTableMapPhysical(rsdpPhysical, sizeof(ACPI_TABLE_RSDP), (const void**)&rsdp);
    if (status != OS_EOK) {
        ERROR("ACPI: the RSDP at 0x%llx can't be mapped: %u", (unsigned long long)rsdpPhysical, status);
        return status;
    }

    // ACPICA does not check the RSDP that UEFI passes. A bad checksum here is
    // logged and the root table is read anyway.
    status = AcpiTableCheckRootPointer(rsdp, sizeof(ACPI_TABLE_RSDP));
    if (status != OS_EOK) {
        WARNING("ACPI: the RSDP at 0x%llx (revision %u) has a bad checksum, it is used anyway",
                (unsigned long long)rsdpPhysical, rsdp->Revision);
    }

    // The XSDT is used when the RSDP is new enough to name one.
    if (rsdp->Revision > 1 && rsdp->XsdtPhysicalAddress != 0) {
        rootPhysical = rsdp->XsdtPhysicalAddress;
        entrySize = __XSDT_ENTRY_SIZE;
        name = "XSDT";
    } else {
        rootPhysical = rsdp->RsdtPhysicalAddress;
        entrySize = __RSDT_ENTRY_SIZE;
        name = "RSDT";
    }
    AcpiTableUnmapPhysical(rsdp, sizeof(ACPI_TABLE_RSDP));

    status = AcpiTableMapPhysical(rootPhysical, sizeof(ACPI_TABLE_HEADER), (const void**)&header);
    if (status != OS_EOK) {
        ERROR("ACPI: the %s header at 0x%llx can't be mapped: %u", name, (unsigned long long)rootPhysical, status);
        return status;
    }
    length = header->Length;
    AcpiTableUnmapPhysical(header, sizeof(ACPI_TABLE_HEADER));

    // ACPICA refuses a root table that has no room for one entry.
    if (length < sizeof(ACPI_TABLE_HEADER) + entrySize) {
        ERROR("ACPI: the %s at 0x%llx is %u bytes, too short for one entry", name,
              (unsigned long long)rootPhysical, length);
        return OS_EINVALPARAMS;
    }

    status = AcpiTableMapPhysical(rootPhysical, length, (const void**)&header);
    if (status != OS_EOK) {
        ERROR("ACPI: the %s at 0x%llx (%u bytes) can't be mapped: %u", name, (unsigned long long)rootPhysical,
              length, status);
        return status;
    }

    sum = __Checksum(header, length);
    if (sum != 0) {
        WARNING("ACPI: the %s at 0x%llx has checksum 0x%02x, it should be 0x%02x, it is used anyway", name,
                (unsigned long long)rootPhysical, header->Checksum, (uint8_t)(header->Checksum - sum));
    }

    // The entries are only 4-byte aligned, so each one is copied out. A
    // trailing piece shorter than one entry is ignored.
    count = (length - (uint32_t)sizeof(ACPI_TABLE_HEADER)) / entrySize;
    entries = (const uint8_t*)header + sizeof(ACPI_TABLE_HEADER);
    for (uint32_t i = 0; i < count; i++) {
        uint64_t physical = 0;

        if (entrySize == __XSDT_ENTRY_SIZE) {
            memcpy(&physical, entries + i * entrySize, sizeof(uint64_t));
        } else {
            uint32_t physical32;
            memcpy(&physical32, entries + i * entrySize, sizeof(uint32_t));
            physical = physical32;
        }

        // A zero entry is a free slot. ACPICA skips it silently too.
        if (physical == 0) {
            continue;
        }
        __AddTable(physical, name);
    }
    AcpiTableUnmapPhysical(header, length);

    DEBUG("ACPI: %u tables from the %s at 0x%llx (RSDP 0x%llx), %u skipped", g_acpiTables.Count, name,
          (unsigned long long)rootPhysical, (unsigned long long)rsdpPhysical, g_acpiTables.Skipped);
    return OS_EOK;
}

oserr_t
AcpiTablesInitialize(void)
{
    uint64_t rsdp;
    oserr_t  status;

    if (g_acpiTables.State != __AcpiTablesNotRead) {
        ERROR("ACPI: the tables were already read");
        return OS_EBUSY;
    }

    status = __FindRootPointer(&rsdp);
    if (status != OS_EOK) {
        WARNING("ACPI: no RSDP found, ACPI is not used");
        g_acpiTables.State = __AcpiTablesFailed;
        return OS_ENOENT;
    }

    status = __ReadRootTable(rsdp);
    if (status != OS_EOK) {
        g_acpiTables.State = __AcpiTablesFailed;
        return status;
    }
    g_acpiTables.RootPointer = rsdp;
    g_acpiTables.State = __AcpiTablesReady;
    return OS_EOK;
}

oserr_t
AcpiTableFind(
    _In_  const char*               signature,
    _In_  uint32_t                  instance,
    _Out_ const ACPI_TABLE_HEADER** tableOut)
{
    uint32_t found = 0;

    if (signature == NULL || tableOut == NULL) {
        return OS_EINVALPARAMS;
    }
    if (g_acpiTables.State != __AcpiTablesReady) {
        return OS_ENOENT;
    }

    for (uint32_t i = 0; i < g_acpiTables.Count; i++) {
        if (memcmp(g_acpiTables.Records[i].Signature, signature, ACPI_NAMESEG_SIZE)) {
            continue;
        }
        if (found++ == instance) {
            *tableOut = g_acpiTables.Records[i].Table;
            return OS_EOK;
        }
    }
    return OS_ENOENT;
}

oserr_t
AcpiTableGetFadt(
    _Out_ const ACPI_TABLE_FADT** fadtOut)
{
    if (fadtOut == NULL) {
        return OS_EINVALPARAMS;
    }
    if (g_acpiTables.State != __AcpiTablesReady || g_acpiTables.FadtState != __AcpiFadtCopied) {
        return OS_ENOENT;
    }
    *fadtOut = &g_acpiTables.Fadt;
    return OS_EOK;
}

oserr_t
AcpiTableGetRootPointer(
    _Out_ uint64_t* physicalOut)
{
    if (physicalOut == NULL) {
        return OS_EINVALPARAMS;
    }
    if (g_acpiTables.State != __AcpiTablesReady) {
        return OS_ENOENT;
    }
    *physicalOut = g_acpiTables.RootPointer;
    return OS_EOK;
}
