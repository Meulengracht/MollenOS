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
 */

// acpiinterface.h must come first, so ACPICA sets up its platform definitions
// before the DDK table headers are included.
#include <acpiinterface.h>
#include <ddk/pci/mcfg.h>
#include <arch/io.h>
#include <debug.h>
#include <memoryspace.h>
#include <os/barrier.h>

#include "pci.h"

// The MCFG table is never released once it is set. It is only set after the
// whole table has been validated, and before any AML can do PCI accesses.
static ACPI_TABLE_HEADER* g_pciMcfg;
static int                g_pciMcfgInvalid;

void
AcpiPciInitializeConfig(void)
{
    ACPI_TABLE_HEADER* table;
    ACPI_STATUS        status;

    status = AcpiGetTable(ACPI_SIG_MCFG, 0, &table);
    if (status == AE_NOT_FOUND) {
        return;
    }

    if (ACPI_FAILURE(status)) {
        g_pciMcfgInvalid = 1;
        return;
    }

    if (__PciValidateMcfg(table, table->Length) != OS_EOK) {
        ERROR("ACPI PCI: invalid MCFG; configuration access disabled");
        g_pciMcfgInvalid = 1;
        AcpiPutTable(table);
        return;
    }

    g_pciMcfg = table;
}

/**
 * @brief Maps the 4 KiB configuration space of one PCI function.
 *
 * The page is mapped as non-cached Device memory on every architecture. The
 * ACPICA mapper (AcpiOsMapMemory) is not used here on purpose. It takes the
 * cache setting from the firmware memory map, and firmware may list the ECAM
 * window with the write-back bit, which would map configuration registers as
 * cached memory. The mapping is persistent, so unmapping it never frees the
 * physical pages.
 *
 * @param physical The physical address of the function's configuration space.
 *                 Must be 4 KiB aligned.
 * @return The virtual address of the mapping, or 0 if the page could not be
 *         mapped.
 */
static uintptr_t
__MapConfigFunction(
    _In_ uint64_t physical)
{
    uintptr_t mapping;
    oserr_t   status;

    if (physical > UINTPTR_MAX - 4095) {
        ERROR("ACPI PCI: configuration space at 0x%llx is out of the address range",
              (unsigned long long)physical);
        return 0;
    }
    status = MemorySpaceMap(
        GetDomainMemorySpace(),
        &(struct MemorySpaceMapOptions) {
            .PhysicalStart = (uintptr_t)physical,
            .Length = 4096,
            .Flags = MAPPING_COMMIT | MAPPING_NOCACHE | MAPPING_DEVICE | MAPPING_PERSISTENT,
            .PlacementFlags = MAPPING_PHYSICAL_CONTIGUOUS | MAPPING_VIRTUAL_GLOBAL
        },
        &mapping
    );
    if (status != OS_EOK) {
        ERROR("ACPI PCI: mapping configuration space at 0x%llx failed: %u",
              (unsigned long long)physical, status);
        return 0;
    }
    return mapping;
}

/**
 * @brief Orders one configuration access against the accesses around it.
 *
 * Called before and after each access. mb() is a full memory barrier (dmb sy
 * on AArch64, mfence on amd64, a locked add on i386). It keeps the access in
 * order with other device register accesses and with the page table store of
 * the unmap that follows.
 *
 * No dsb is needed here to finish the access before the mapping is removed.
 * On AArch64 the unmap ends in __SynchronizeTables, in
 * arch/aarch64/common/memory.c. It runs dsb ishst, tlbi vmalle1is, dsb ish
 * and isb after the page table entry is cleared. The dsb after the TLB
 * invalidation waits until every access that used the old translation is
 * complete.
 */
static void
__ConfigBarrier(void)
{
    mb();
}

ACPI_STATUS
AcpiPciConfig(
    _In_    ACPI_PCI_ID* id,
    _In_    UINT32       reg,
    _InOut_ UINT64*      value,
    _In_    UINT32       width,
    _In_    int          write)
{
    const ACPI_MCFG_ALLOCATION* entry = NULL;
    uint64_t                    physical;
    uintptr_t                   mapping;
    uintptr_t                   address;
    size_t                      bytes;
    oserr_t                     status;

#if defined(__i386__) || defined(__amd64__)
    size_t                      legacyValue;
#endif

    // PCI configuration accesses are 8, 16 or 32 bits. ACPICA splits wider
    // fields for us, and any other width could cross into the next register
    // or function without anyone noticing.
    if (width != 8 && width != 16 && width != 32) {
        return AE_BAD_PARAMETER;
    }

    bytes = width / 8;
    if (id->Bus > 255 || id->Device > 31 || id->Function > 7) {
        return AE_BAD_PARAMETER;
    }

    if (reg >= 4096 || bytes > 4096 - reg || (reg & (bytes - 1))) {
        return AE_BAD_PARAMETER;
    }

    if (g_pciMcfgInvalid) {
        return AE_BAD_DATA;
    }
    
    if (g_pciMcfg != NULL) {
        entry = __PciFindMcfg(g_pciMcfg, id->Segment, id->Bus, id->Bus);
    }

    if (entry == NULL) {
#if defined(__i386__) || defined(__amd64__)
        // The legacy configuration ports can only reach segment 0 and the first
        // 256 bytes. Accesses to other segments or extended registers must never
        // be sent through them.
        if (id->Segment == 0 && reg + bytes <= 256) {
            if (write) {
                status = WriteDirectPci(id->Bus, id->Device, id->Function, reg, bytes, (size_t)*value);
            } else {
                status = ReadDirectPci(id->Bus, id->Device, id->Function, reg, bytes, &legacyValue);
                if (status == OS_EOK) {
                    *value = legacyValue;
                }
            }
            return status == OS_EOK ? AE_OK : AE_ERROR;
        }
#endif
        return AE_NOT_EXIST;
    }

    physical = entry->Address + ((uint64_t)id->Bus << 20) +
        ((uint64_t)id->Device << 15) + ((uint64_t)id->Function << 12);
    mapping = __MapConfigFunction(physical);
    if (!mapping) {
        return AE_NO_MEMORY;
    }
    
    address = mapping + reg;
    __ConfigBarrier();

    if (write) {
        if (bytes == 1) {
            *(volatile uint8_t*)address = (uint8_t)*value;
        } else if (bytes == 2) {
            *(volatile uint16_t*)address = (uint16_t)*value;
        } else {
            *(volatile uint32_t*)address = (uint32_t)*value;
        }
    } else {
        if (bytes == 1) {
            *value = *(volatile uint8_t*)address;
        } else if (bytes == 2) {
            *value = *(volatile uint16_t*)address;
        } else {
            *value = *(volatile uint32_t*)address;
        }
    }

    __ConfigBarrier();
    
    // The mapping is persistent, so unmapping only removes the virtual mapping
    // and never frees the configuration pages described by firmware.
    status = MemorySpaceUnmap(GetDomainMemorySpace(), mapping, 4096);
    if (status != OS_EOK) {
        ERROR("ACPI PCI: unmapping configuration space at 0x%llx failed: %u",
              (unsigned long long)physical, status);
        return AE_ERROR;
    }
    return AE_OK;
}
