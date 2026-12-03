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
 * PCI host discovery through the legacy x86 configuration ports (0xCF8 and
 * 0xCFC). Used for an ACPI root bridge on segment 0 that has no ECAM window,
 * and on machines without ACPI when the primary discovery method found no
 * host. Only builds with __OSCONFIG_HAS_LEGACY_PCI have these ports.
 */

//#define __TRACE

#include <ddk/utils.h>

#include <bus/pci/discovery-private.h>
#include <bus/pci/host-private.h>
#include <bus/pci/scan.h>
#include <bus/pci/hosts/legacy.h>

#ifdef __OSCONFIG_HAS_LEGACY_PCI
void
PciDiscoverLegacyHost(
    _In_ const struct AcpiPciRoot* root)
{
    PciHost_t* host;
    oserr_t    status;

    TRACE("PciDiscoverLegacyHost()");

    status = PciLegacyHostCreate(&host);
    if (status != OS_EOK) {
        ERROR("PciDiscoverLegacyHost: failed to create host (%u)", status);
        PciDiscoveryRecordError(status);
        PciDiscoveryDiscardHost(host, NULL);
        return;
    }
    
    if (root != NULL) {
        // The legacy configuration ports can only reach segment 0. We use the
        // bus range of the ACPI root as it is, and do not try to guess any
        // additional roots.
        if (root->Segment != 0) {
            WARNING("PciDiscoverLegacyHost: legacy ports reach segment 0 only, segment %u buses %u-%u "
                "are not scanned", root->Segment, root->BusStart, root->BusEnd);
            PciDiscoveryDiscardHost(host, NULL);
            return;
        }
        
        host->Identification.BusStart = root->BusStart;
        host->Identification.BusEnd = root->BusEnd;
    }

    // PciDiscoveryAttachHost logs and records its own failure.
    status = PciDiscoveryAttachHost(host, root, NULL);
    if (status != OS_EOK) {
        return;
    }
    
    if (root != NULL) {
        PciCheckBus(host->RootDevice, root->BusStart);
    } else {
        PciScanLegacyRoots(host);
    }
    PciNumberPendingBridges(host);
}
#endif
