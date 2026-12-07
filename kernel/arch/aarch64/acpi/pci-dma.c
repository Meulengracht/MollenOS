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
#include <debug.h>

#include "iort.h"
#include "tables.h"
#include "../../../acpi/pci.h"
#if defined(VALI_ARM64_SMMU)
#include "../smmu/units.h"
#endif

// Asks whether the root of a segment sends its DMA through an SMMU unit that
// the kernel starts. Raspberry Pi builds have no ACPI and do not compile this
// file, so the only builds here without VALI_ARM64_SMMU are those of the
// native SMMUv3 boot test. They start no unit through units.c, so no root is
// translated.
static oserr_t
__GetPciTranslatedLimit(
    _In_  uint16_t  segment,
    _Out_ uint64_t* addressLimitOut)
{
#if defined(VALI_ARM64_SMMU)
    return ArmSMMUUnitsGetTranslatedPciLimit(segment, addressLimitOut);
#else
    (void)segment;
    (void)addressLimitOut;
    return OS_ENOTSUPPORTED;
#endif
}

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
    ACPI_TABLE_HEADER*        viot = NULL;
    ACPI_STATUS               acpiStatus;
    uint64_t                  limit;
    oserr_t                   status;
    oserr_t                   translatedStatus;

    if (dmaOut == NULL) {
        return OS_EINVALPARAMS;
    }

    // The Virtual I/O Translation Table (VIOT) is used by virtual machines for
    // an address-translation model we do not support. If a VIOT table exists,
    // refuse direct DMA even when other tables look compatible.
    acpiStatus = AcpiGetTable(ACPI_SIG_VIOT, 1, &viot);
    if (ACPI_SUCCESS(acpiStatus)) {
        AcpiPutTable(viot);
        WARNING("ACPI PCI DMA: segment %u requires VIOT support", segment);
        return OS_ENOTSUPPORTED;
    }

    if (acpiStatus != AE_NOT_FOUND) {
        ERROR("ACPI PCI DMA: segment %u VIOT lookup failed (%u)", segment, acpiStatus);
        return acpiStatus == AE_NO_MEMORY ? OS_EOOM : OS_EUNKNOWN;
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
        translatedStatus = __GetPciTranslatedLimit(segment, &limit);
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
ArchAcpiGetPciDma(
    _In_  ACPI_HANDLE               rootHandle,
    _In_  const struct AcpiPciRoot* root,
    _Out_ AcpiPciDma_t*             dmaOut)
{
    AcpiPciDmaProperties_t properties;
    AcpiPciDma_t           dma = { 0 };
    oserr_t                status;

    if (rootHandle == NULL || root == NULL || dmaOut == NULL) {
        return OS_EINVALPARAMS;
    }

    // Direct and translated DMA on Arm require _CCA to equal 1, meaning
    // hardware keeps device memory accesses in sync with the CPU caches. An
    // ACPI _DMA address window list is rejected too, because it restricts
    // which addresses devices behind a bridge can reach, and we currently
    // apply one DMA policy to the whole PCI root.
    status = AcpiPciReadDmaProperties(rootHandle, &properties);
    if (status != OS_EOK) {
        ERROR("ACPI PCI DMA: root %u segment %u namespace read failed (%u)",
              root->Id, root->Segment, status);
        return status;
    }

    if (!properties.CoherencyPresent || !properties.Coherent || properties.HasDma) {
        WARNING("ACPI PCI DMA: root %u segment %u requires coherent _CCA and absent _DMA",
                root->Id, root->Segment);
        return OS_ENOTSUPPORTED;
    }

    status = __GetPciDmaPolicy(root->Segment, &dma);
    if (status != OS_EOK) {
        return status;
    }

    dma.CachePolicy = SHMDeviceCacheCoherent;

    *dmaOut = dma;
    return OS_EOK;
}
