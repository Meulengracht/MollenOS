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

#include <arch/acpi.h>
#include <firmware/acpi/acpi.h>
#include <interrupts/interrupts.h>
#include <string.h>

oserr_t
ArchAcpiGetPciSegmentDma(
    _In_  uint32_t              segment,
    _Out_ OSFirmwareDmaRoute_t* routeOut)
{
    _CRT_UNUSED(segment);

    if (routeOut == NULL) {
        return OS_EINVALPARAMS;
    }

    // No IOMMU unit is started on x86, so devices use physical addresses,
    // and DMA is cache coherent.
    memset(routeOut, 0, sizeof(OSFirmwareDmaRoute_t));
    routeOut->Status = OS_EOK;
    routeOut->Flags = ACPI_PCI_DMA_DIRECT;
    routeOut->TableCoherent = 1;
    routeOut->AddressLimit = UINT64_MAX;
    return OS_EOK;
}

