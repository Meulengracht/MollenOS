/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * PCI host discovery through ACPI. The side that runs the AML interpreter
 * (PciAcpiQuery) reports each PCI root bridge of the ACPI namespace. The
 * MCFG table says where the ECAM window of each root is. A root without an
 * ECAM window falls back to the legacy configuration ports, on builds that
 * have them.
 */

#include <ddk/firmware/acpi/tables.h>
#include <pci-mcfg.h>
#include <bus/pci/acpi-query.h>
#include <os/syslog.h>
#include <stdlib.h>

#include <bus/pci/discovery-private.h>

void
PciDiscoverAcpiHosts(void)
{
    ACPI_TABLE_HEADER*          header = NULL;
    const ACPI_MCFG_ALLOCATION* entry;
    struct AcpiPciQuery         query = { .Type = AcpiPciQueryRoot };
    union AcpiPciResult         result;
    struct AcpiPciRoot          root;
    oserr_t                     status;

    // A machine without an MCFG is a normal answer. Its roots are reached
    // through the legacy ports or are reported as not covered below.
    status = AcpiQueryTable(ACPI_SIG_MCFG, &header);
    if (status == OS_ENOENT || status == OS_ENOTSUPPORTED) {
        TRACE("ACPI PCI: no MCFG (%u)", status);
    } else if (status != OS_EOK) {
        ERROR("ACPI PCI: MCFG could not be read (%u)", status);
        PciDiscoverySetResult(status);
        free(header);
        return;
    } else {
        status = PciValidateMcfg(header, header->Length);
        if (status == OS_ENOENT || status == OS_ENOTSUPPORTED) {
            // OS_ENOENT means the table has no allocations. The table is kept
            // on purpose: searching it below finds no entry, so every root
            // takes the same path as on a machine without an MCFG.
            TRACE("ACPI PCI: MCFG has no usable allocation (%u)", status);
        } else if (status != OS_EOK) {
            ERROR("ACPI PCI: MCFG rejected (%u)", status);
            PciDiscoverySetResult(status);
            free(header);
            return;
        }
    }

    for (query.Index = 0; ; query.Index++) {
        status = PciAcpiQuery(&query, &result);
        if (status == OS_ENOENT) {
            break;
        }

        if (status != OS_EOK) {
            ERROR("ACPI PCI: root query failed (%u)", status);
            PciDiscoverySetResult(status);
            break;
        }

        root = result.Root;
        if (PciDiscoveryHostExists(root.Segment, root.BusStart, root.BusEnd)) {
            continue;
        }
        
        // MCFG only describes where configuration space is. Several roots can
        // share one MCFG entry with separate bus ranges, so _CRS is what decides
        // which buses and CPU windows belong to this host.
        entry = header != NULL ? PciFindMcfg(header, root.Segment, root.BusStart, root.BusEnd) : NULL;
        if (entry != NULL) {
            PciDiscoverEcamHost(root.Segment, root.BusStart, root.BusEnd,
                entry->Address + ((uint64_t)root.BusStart << 20), NULL, NULL, &root);
        } else {
#ifdef __OSCONFIG_HAS_LEGACY_PCI
            if (root.Segment == 0) {
                PciDiscoverLegacyHost(&root);
                continue;
            }
#endif
            WARNING("ACPI PCI: no configuration coverage for segment %u buses %u-%u",
                root.Segment, root.BusStart, root.BusEnd);
        }
    }
    free(header);
}
