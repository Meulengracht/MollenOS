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
 * Boot-time IOMMU hooks for AArch64 (dma/iommu.h). With VALI_ARM64_SMMU,
 * discovery decodes the IORT, probes the SMMU units that may be started and
 * adds them to the shared boot unit list (smmu/units.c). The shared list
 * starts them and polls them for faults (memory/dma/iommu/boot-units.c). A
 * PCI function behind a started unit has a route. A named component behind
 * an MMU-500 that is not started has a direct route when firmware left all
 * its streams untranslated (smmu/units.c).
 *
 * The build sets VALI_ARM64_SMMU for every generic build with ACPI support
 * (kernel/arch/aarch64/CMakeLists.txt), and only for those. So this file
 * checks VALI_ARM64_SMMU alone, for the SMMU units and for the IORT. Raspberry
 * Pi builds have neither. There discovery adds no unit, no PCI function has
 * a route and there are no ACPI namespace devices.
 */

#include <debug.h>
#include <dma/iommu.h>
#include <os/types/acpi_pci.h>
#include <string.h>

#if defined(VALI_ARM64_SMMU)
#include <firmware/acpi/path.h>
#include <arch/iommu.h>
#include <arm64/iort.h>
#include "units.h"
#endif

void
ArchIommuDiscover(void)
{
#if defined(VALI_ARM64_SMMU)
    oserr_t status;

    // ArmSMMUUnitsDiscover logs each unit it skips. A failure here leaves every
    // unit as firmware set it up, and the boot continues.
    status = ArmSMMUUnitsDiscover();
    if (status != OS_EOK && status != OS_ENOENT) {
        ERROR("ArchIommuDiscover: SMMU discovery failed, no unit will be started: %u", status);
    }
#else
    TRACE("ArchIommuDiscover: no SMMU unit is started in this build");
#endif
}

oserr_t
ArchIommuResolvePci(
    _In_  const OSDmaRequester_t* requester,
    _Out_ DMAIOMMURoute_t*        routeOut)
{
    if (requester == NULL || routeOut == NULL) {
        ERROR("ArchIommuResolvePci: missing requester or route output");
        return OS_EINVALPARAMS;
    }

    // The IORT maps requester IDs to stream IDs without naming any bridge, so
    // the path of the function is not used.
#if defined(VALI_ARM64_SMMU)
    return ArmSMMUUnitsResolvePci(requester->Segment, (uint16_t)requester->Id, routeOut);
#else
    TRACE("ArchIommuResolvePci: %u:%04x has no started SMMU unit in this build",
          requester->Segment, requester->Id);
    return OS_ENOTSUPPORTED;
#endif
}

#if defined(VALI_ARM64_SMMU)
// Finds the IORT named component of a padded path. The IORT usually writes
// short names without their '_' padding, so each node path is padded before
// it is compared. A node path that can't be padded matches nothing.
static const ArmIortNode_t*
__FindNamedComponent(
    _In_ const ArmIortCatalogue_t* catalogue,
    _In_ const char*               path)
{
    char    candidate[ACPI_PATH_NORMALIZED_MAX];
    oserr_t status;

    for (uint32_t i = 0; i < ArmIortGetNodeCount(catalogue); i++) {
        const ArmIortNode_t* node = ArmIortGetNode(catalogue, i);

        if (node->Type != ArmIortNamedComponent || node->AcpiPath == NULL) {
            continue;
        }

        status = AcpiPathNormalize(node->AcpiPath, SIZE_MAX, candidate, sizeof(candidate));
        if (status != OS_EOK) {
            TRACE("__FindNamedComponent: IORT path %s can't be compared: %u", node->AcpiPath, status);
            continue;
        }

        if (!strcmp(candidate, path)) {
            return node;
        }
    }
    return NULL;
}

// Checks whether a mapping of a named component sends its DMA to an SMMU.
// Mappings that carry the interrupts of an SMMU or a PMCG are not DMA, and
// mappings to an ITS group only carry message interrupts.
static bool
__MapsToSmmu(
    _In_ const ArmIortCatalogue_t* catalogue,
    _In_ const ArmIortNode_t*      node)
{
    for (uint32_t i = 0; i < node->MappingCount; i++) {
        const ArmIortMapping_t* mapping = &node->Mappings[i];
        const ArmIortNode_t*    target = ArmIortGetNode(catalogue, mapping->TargetIndex);

        if (mapping->IsOwnInterruptMapping) {
            continue;
        }
        if (target->Type == ArmIortSmmu || target->Type == ArmIortSmmuV3) {
            return true;
        }
    }
    return false;
}
#endif

oserr_t
ArchIommuResolveAcpiDevice(
    _In_  const char*           path,
    _Out_ OSFirmwareDmaRoute_t* routeOut)
{
#if defined(VALI_ARM64_SMMU)
    const ArmIortCatalogue_t* catalogue;
    const ArmIortNode_t*      node;
    uint32_t                  flags = ACPI_PCI_DMA_DIRECT;
    oserr_t                   status;
#endif

    if (path == NULL || routeOut == NULL) {
        ERROR("ArchIommuResolveAcpiDevice: missing path or route output");
        return OS_EINVALPARAMS;
    }
    memset(routeOut, 0, sizeof(OSFirmwareDmaRoute_t));

#if defined(VALI_ARM64_SMMU)
    // A system without an IORT names no device, so none has a route.
    status = ArmIortGetCatalogue(&catalogue);
    if (status != OS_EOK) {
        TRACE("ArchIommuResolveAcpiDevice: %s: no IORT catalogue: %u", path, status);
        routeOut->Status = OS_ENOENT;
        return OS_EOK;
    }

    node = __FindNamedComponent(catalogue, path);
    if (node == NULL) {
        routeOut->Status = OS_ENOENT;
        return OS_EOK;
    }

    if (node->DmaStatus != OS_EOK) {
        WARNING("ArchIommuResolveAcpiDevice: %s: the IORT node gives no usable DMA: %u", path, node->DmaStatus);
        routeOut->Status = OS_ENOTSUPPORTED;
        return OS_EOK;
    }

    // Named components behind allowlisted MMU-500 units use translated DMA.
    // Behind an unstarted MMU-500, direct DMA is allowed when firmware left
    // all streams untranslated (docs/acpi-device-bus-design.md, D20).
    if (__MapsToSmmu(catalogue, node)) {
        status = ArmSMMUUnitsGetNamedComponentRoute(path, &flags);
        if (status != OS_EOK) {
            routeOut->Status = OS_ENOTSUPPORTED;
            return OS_EOK;
        }
    }

    routeOut->Status = OS_EOK;
    routeOut->Flags = flags;
    routeOut->TableCoherent = node->CachePolicy == SHMDeviceCacheCoherent ? 1 : 0;
    routeOut->AddressLimit = node->AddressLimit;
    return OS_EOK;
#else
    // Device Tree builds have no ACPI namespace devices.
    routeOut->Status = OS_ENOTSUPPORTED;
    return OS_EOK;
#endif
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
    TRACE("ArchIommuResolveDeviceTree: phandle 0x%x has no Device Tree IOMMU in this build", phandle);
    return OS_ENOTSUPPORTED;
}

oserr_t
ArchIommuResolveAcpiDomain(
    _In_  const char*                path,
    _Out_ DMAIOMMUUnit_t**           unitOut,
    _Out_ uint32_t*                  hardwareIDs,
    _In_  uint32_t                   capacity,
    _Out_ uint32_t*                  countOut,
    _Out_ enum SHMDeviceCachePolicy* cachePolicyOut,
    _Out_ uint64_t*                  addressLimitOut)
{
    if (path == NULL || unitOut == NULL || hardwareIDs == NULL || capacity == 0 ||
        countOut == NULL || cachePolicyOut == NULL || addressLimitOut == NULL) {
        return OS_EINVALPARAMS;
    }

#if defined(VALI_ARM64_SMMU)
    return ArmSMMUUnitsResolveAcpiDevice(
        path,
        unitOut,
        hardwareIDs,
        capacity,
        countOut,
        cachePolicyOut,
        addressLimitOut
    );
#else
    TRACE("ArchIommuResolveAcpiDomain: %s has no translated ACPI domain support in this build", path);
    return OS_ENOTSUPPORTED;
#endif
}

oserr_t
ArchIommuGetReservedMemory(
    _In_  const OSDmaRequester_t*       requester,
    _Out_ struct DMAIOMMUReservedRange* ranges,
    _In_  uint32_t                      capacity,
    _Out_ uint32_t*                     countOut)
{
    if (requester == NULL || ranges == NULL || countOut == NULL) {
        ERROR("ArchIommuGetReservedMemory: missing requester, ranges or count output");
        return OS_EINVALPARAMS;
    }

    // The IORT names such memory in RMR nodes. A unit with an RMR node for one
    // of its stream IDs is not started (smmu/units.c), so no requester of a
    // started unit has any. Builds without VALI_ARM64_SMMU start no unit.
    (void)capacity;
    *countOut = 0;
    return OS_EOK;
}
