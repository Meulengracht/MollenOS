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
 * Boot-time IOMMU hooks for x86 (dma/iommu.h). Intel and AMD units are not
 * supported yet, so x86 adds no unit to the shared boot unit list and no PCI
 * function has a route.
 */

#include <debug.h>
#include <dma/iommu.h>
#include <os/types/acpi_pci.h>
#include <string.h>

void
ArchIommuDiscover(void)
{
    TRACE("ArchIommuDiscover: x86 starts no IOMMU unit");
}

oserr_t
ArchIommuResolvePci(
    _In_  uint32_t         segment,
    _In_  uint16_t         requesterId,
    _Out_ DMAIOMMURoute_t* routeOut)
{
    if (routeOut == NULL) {
        ERROR("ArchIommuResolvePci: missing route output for %u:%04x", segment, requesterId);
        return OS_EINVALPARAMS;
    }

    TRACE("ArchIommuResolvePci: %u:%04x has no IOMMU support on x86", segment, requesterId);
    return OS_ENOTSUPPORTED;
}

oserr_t
ArchIommuResolveAcpiDevice(
    _In_  const char*           path,
    _Out_ OSFirmwareDmaRoute_t* routeOut)
{
    if (path == NULL || routeOut == NULL) {
        ERROR("ArchIommuResolveAcpiDevice: missing path or route output");
        return OS_EINVALPARAMS;
    }

    // x86 starts no IOMMU unit, so every device uses physical addresses, and
    // x86 keeps device DMA coherent with the CPU caches.
    memset(routeOut, 0, sizeof(OSFirmwareDmaRoute_t));
    routeOut->Status = OS_EOK;
    routeOut->Flags = ACPI_PCI_DMA_DIRECT;
    routeOut->TableCoherent = 1;
    routeOut->AddressLimit = UINT64_MAX;
    return OS_EOK;
}

oserr_t
ArchIommuResolveDeviceTree(
    _In_  uint32_t         phandle,
    _Out_ DMAIOMMURoute_t* routeOut)
{
    if (routeOut == NULL) {
        return OS_EINVALPARAMS;
    }

    (void)phandle;
    TRACE("ArchIommuResolveDeviceTree: phandle 0x%x has no IOMMU support on x86", phandle);
    return OS_ENOTSUPPORTED;
}
