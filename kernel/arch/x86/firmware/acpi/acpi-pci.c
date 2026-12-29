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
 * The DMA answer for the PCI root of one segment on x86 (arch/firmware.h). With
 * VALI_X86_IOMMU it depends on the Intel VT-d units of the segment
 * (iommu/units.c). Without it every root uses direct DMA.
 */

#include <arch/firmware.h>
#include <os/types/acpi_pci.h>
#include <firmware/acpi/acpi.h>
#include <interrupts/interrupts.h>
#include <string.h>

#if defined(VALI_X86_IOMMU)
#include <x86/iommu-units.h>
#endif

oserr_t
ArchAcpiGetPciSegmentDma(
    _In_  uint32_t              segment,
    _Out_ OSFirmwareDmaRoute_t* routeOut)
{
    if (routeOut == NULL) {
        return OS_EINVALPARAMS;
    }

#if defined(VALI_X86_IOMMU)
    return X86IommuUnitsGetPciSegmentRoute(segment, routeOut);
#else
    // No IOMMU unit is started in this build, so devices use physical
    // addresses, and DMA is cache coherent.
    _CRT_UNUSED(segment);
    memset(routeOut, 0, sizeof(OSFirmwareDmaRoute_t));
    routeOut->Status = OS_EOK;
    routeOut->Flags = ACPI_PCI_DMA_DIRECT;
    routeOut->TableCoherent = 1;
    routeOut->AddressLimit = UINT64_MAX;
    return OS_EOK;
#endif
}

