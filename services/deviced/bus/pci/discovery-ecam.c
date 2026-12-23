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
 * Creation of a PCI host whose configuration space is an ECAM window. ACPI
 * (an MCFG entry) and the device tree (a "pci-host-ecam-generic" node) both
 * describe such hosts, and both discovery methods call PciDiscoverEcamHost.
 */

//#define __TRACE

#include <ddk/utils.h>

#include <bus/pci/discovery-private.h>
#include <bus/pci/host-private.h>
#include <bus/pci/scan.h>
#include <bus/pci/hosts/ecam.h>

void
PciDiscoverEcamHost(
    _In_ uint32_t                  segment,
    _In_ uint8_t                   busStart,
    _In_ uint8_t                   busEnd,
    _In_ uint64_t                  base,
    _In_ const struct FdtPciHost*  firmwareHost,
    _In_ struct FdtTree*           tree,
    _In_ const struct AcpiPciRoot* acpiRoot)
{
    PciHost_t* host;
    oserr_t    status;
    
    struct PciEcamHostConfiguration configuration = {
        .Identification = {
            .Segment = segment,
            .BusStart = busStart,
            .BusEnd = busEnd
        },
        .Base = base,
        .IoResourcePolicy = PciIoResourceMemory,
        .DownLinkRead = PciHostDownLinkUnknown,
        .Firmware = firmwareHost
    };

    TRACE("PciDiscoverEcamHost(segment=%u, buses=%u-%u, base=0x%llx)",
        segment, busStart, busEnd, (unsigned long long)base);

    if (PciDiscoveryHostExists(segment, busStart, busEnd)) {
        TRACE("PciDiscoverEcamHost: skipping existing segment %u, buses %u-%u",
            segment, busStart, busEnd);
        return;
    }

#ifdef __OSCONFIG_HAS_LEGACY_PCI
    // An MCFG host on a PC. I/O BARs are processor ports there, and a request
    // that no device answers reads as all ones.
    if (firmwareHost == NULL) {
        configuration.IoResourcePolicy = PciIoResourcePorts;
        configuration.DownLinkRead = PciHostDownLinkReadsOnes;
    }
#endif
    
    status = PciEcamHostCreate(&configuration, &host);
    if (status != OS_EOK) {
        ERROR("PciDiscoverEcamHost: failed to create segment %u, buses %u-%u, base 0x%llx (%u)",
            segment, busStart, busEnd, (unsigned long long)base, status);
        PciDiscoveryRecordError(status);
        PciDiscoveryDiscardHost(host, tree);
        return;
    }

    status = PciDiscoveryAttachHost(host, acpiRoot, tree);
    if (status != OS_EOK) {
        return;
    }
    PciCheckBus(host->RootDevice, busStart);
    PciNumberPendingBridges(host);
}
