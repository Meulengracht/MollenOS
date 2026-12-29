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

#include <arch/firmware.h>
#include <os/types/acpi_pci.h>
#include <arm64/iort.h>
#include <debug.h>
#include <firmware/acpi/tables.h>
#include <string.h>

#include "units.h"

// Reads the address limit and the kind of DMA of the root of a segment from
// the ACPI tables. Direct DMA is used when the IORT allows it. Translated DMA
// is only tried when the IORT refused direct DMA, for example because the
// root sends its requester IDs to an SMMU. Only AddressLimit and Flags of
// dmaOut are written, and only on success.
static oserr_t
__GetPciDmaPolicy(
    _In_  uint16_t      segment,
    _Out_ AcpiPciDma_t* dmaOut)
{
    const ArmIortCatalogue_t* catalogue;
    const ACPI_TABLE_HEADER*  viot = NULL;
    uint64_t                  limit;
    oserr_t                   status;
    oserr_t                   translatedStatus;

    if (dmaOut == NULL) {
        return OS_EINVALPARAMS;
    }

    // The Virtual I/O Translation Table (VIOT) is used by virtual machines for
    // an address-translation model we do not support. If a VIOT table exists,
    // refuse direct DMA even when other tables look compatible.
    status = AcpiTableFind(ACPI_SIG_VIOT, 0, &viot);
    if (status == OS_EOK) {
        WARNING("ACPI PCI DMA: segment %u requires VIOT support", segment);
        return OS_ENOTSUPPORTED;
    }

    if (status != OS_ENOENT) {
        ERROR("ACPI PCI DMA: segment %u VIOT lookup failed (%u)", segment, status);
        return status;
    }

    // Read from the IORT catalogue built at boot. The same validated data also
    // feeds SMMU discovery and PCI interrupt lookups.
    status = ArmIortGetCatalogue(&catalogue);
    if (status != OS_EOK) {
        ERROR("ACPI PCI DMA: segment %u IORT discovery failed (%u)", segment, status);
        return status == OS_ENOENT ? OS_ENOTSUPPORTED : status;
    }

    status = ArmIortGetPciDirectLimit(catalogue, segment, &limit);
    if (status == OS_EOK) {
        dmaOut->AddressLimit = limit;
        dmaOut->Flags = ACPI_PCI_DMA_DIRECT;
        return OS_EOK;
    }

    if (status == OS_ENOTSUPPORTED) {
        translatedStatus = ArmSMMUUnitsGetTranslatedPciLimit(segment, &limit);
        if (translatedStatus == OS_EOK) {
            DEBUG("ACPI PCI DMA: segment %u is translated by an SMMU, limit=0x%llx",
                  segment, (unsigned long long)limit);
            dmaOut->AddressLimit = limit;
            dmaOut->Flags = ACPI_PCI_DMA_TRANSLATED;
            return OS_EOK;
        }
    }

    WARNING("ACPI PCI DMA: segment %u has no supported direct or translated policy (%u)", segment, status);
    return status;
}

oserr_t
ArchAcpiGetPciSegmentDma(
    _In_  uint32_t              segment,
    _Out_ OSFirmwareDmaRoute_t* routeOut)
{
    AcpiPciDma_t dma = { 0 };
    oserr_t      status;

    if (routeOut == NULL) {
        return OS_EINVALPARAMS;
    }
    memset(routeOut, 0, sizeof(OSFirmwareDmaRoute_t));

    // PCI segment groups are 16 bits wide. A larger number names no root.
    if (segment > UINT16_MAX) {
        routeOut->Status = OS_ENOENT;
        return OS_EOK;
    }

    // __GetPciDmaPolicy logs why a segment has no route.
    status = __GetPciDmaPolicy((uint16_t)segment, &dma);
    if (status != OS_EOK) {
        routeOut->Status = status;
        return OS_EOK;
    }

    // Both the direct and the translated answer are only given when the
    // IORT root node says the DMA is coherent (ArmIortGetPciDirectLimit and
    // ArmSMMUUnitsGetTranslatedPciLimit check it).
    routeOut->Status = OS_EOK;
    routeOut->Flags = dma.Flags;
    routeOut->TableCoherent = 1;
    routeOut->AddressLimit = dma.AddressLimit;
    return OS_EOK;
}
