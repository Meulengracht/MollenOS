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
 * Raspberry Pi boot-time IOMMU hooks (dma/iommu.h). Discovers BCM2712 IOMMU
 * units from the Device Tree, registers eligible units in the shared boot list,
 * and resolves Device Tree consumer phandles to started units.
 */

#include <arch/iommu.h>
#include <debug.h>
#include <dma/iommu.h>
#include <dma/iommu/boot-units.h>
#include <log.h>
#include <os/types/acpi_pci.h>
#include <string.h>

#include "private.h"

#define __BCM2712_NO_BOOT_INDEX UINT32_MAX

enum __BCM2712DiscoveryState {
    __BCM2712DiscoveryPending = 0,
    __BCM2712DiscoveryDone
};

static BCM2712IommuDiscovery_t     g_discovery;
static BCM2712IommuCache_t         g_caches[BCM2712_IOMMU_MAX_CACHES];
static uint32_t                    g_bootIndexes[BCM2712_IOMMU_MAX_UNITS];
static enum __BCM2712DiscoveryState g_discoveryState;

static oserr_t
__BootStartUnit(
    _In_ void* unit)
{
    return BCM2712IommuUnitStart(unit);
}

static oserr_t
__BootPollUnit(
    _In_  void*            unit,
    _Out_ DMAIOMMUFault_t* faults,
    _In_  uint32_t         capacity,
    _Out_ uint32_t*        countOut)
{
    return BCM2712IommuUnitPoll(unit, faults, capacity, countOut);
}

static DMAIOMMUUnit_t*
__BootGetBackend(
    _In_ void* unit)
{
    return BCM2712IommuUnitGetBackend(unit);
}

static const DMAIOMMUBootUnitOps_t g_bcm2712BootOps = {
    .Start = __BootStartUnit,
    .Poll = __BootPollUnit,
    .GetBackend = __BootGetBackend
};

void
ArchIommuDiscover(void)
{
    const DeviceTree_t* tree = DeviceTreeGet();
    oserr_t             status;

    for (uint32_t i = 0; i < BCM2712_IOMMU_MAX_UNITS; i++) {
        g_bootIndexes[i] = __BCM2712_NO_BOOT_INDEX;
    }

    if (tree == NULL) {
        TRACE("ArchIommuDiscover: no device tree published");
        return;
    }

    status = BCM2712IommuDiscoverTree(tree, &g_discovery);
    if (status != OS_EOK) {
        ERROR("ArchIommuDiscover: BCM2712 DT discovery failed (%u)", status);
        return;
    }

    g_discoveryState = __BCM2712DiscoveryDone;

    for (uint32_t i = 0; i < g_discovery.CacheCount; i++) {
        status = BCM2712IommuCacheInitialize(
            &g_caches[i],
            g_discovery.Caches[i].RegisterBase,
            g_discovery.Caches[i].RegisterLength
        );
        if (status != OS_EOK) {
            WARNING("ArchIommuDiscover: iommuc at 0x%llx initialization failed (%u)",
                    (unsigned long long)g_discovery.Caches[i].RegisterBase, status);
        }
    }

    for (uint32_t i = 0; i < g_discovery.UnitCount; i++) {
        const BCM2712IommuDiscoveredUnit_t* discovered = &g_discovery.Units[i];
        BCM2712IommuDescription_t           description = { 0 };
        BCM2712IommuUnit_t*                 unit = NULL;
        uint32_t                            bootIndex;

        if (discovered->Status != BCM2712IommuNodeEligible) {
            TRACE("ArchIommuDiscover: BCM2712 IOMMU at 0x%llx skipped (status %u)",
                  (unsigned long long)discovered->RegisterBase, (uint32_t)discovered->Status);
            continue;
        }

        if (discovered->CacheIndex != UINT32_MAX &&
            g_caches[discovered->CacheIndex].State != BCM2712IommuCacheReady) {
            WARNING("ArchIommuDiscover: skipping unit 0x%llx because cache %u is unavailable",
                    (unsigned long long)discovered->RegisterBase, discovered->CacheIndex);
            continue;
        }

        description.RegisterBase = discovered->RegisterBase;
        description.RegisterLength = discovered->RegisterLength;
        description.IovaOffset = discovered->IovaOffset;
        description.Cache = discovered->CacheIndex != UINT32_MAX ?
                            &g_caches[discovered->CacheIndex] : NULL;
        description.SiblingCount = discovered->SiblingCount;
        memcpy(description.Siblings, discovered->Siblings,
               discovered->SiblingCount * sizeof(BCM2712IommuSibling_t));

        status = BCM2712IommuUnitCreate(&description, &unit);
        if (status != OS_EOK) {
            WARNING("ArchIommuDiscover: creating unit 0x%llx failed (%u)",
                    (unsigned long long)discovered->RegisterBase, status);
            continue;
        }

        status = DMAIOMMUBootUnitsAdd(&g_bcm2712BootOps, unit, &bootIndex);
        if (status != OS_EOK) {
            oserr_t destroyStatus;

            WARNING("ArchIommuDiscover: adding unit 0x%llx to boot list failed (%u)",
                    (unsigned long long)discovered->RegisterBase, status);
            destroyStatus = BCM2712IommuUnitDestroy(&unit);
            if (destroyStatus != OS_EOK) {
                WARNING("ArchIommuDiscover: destroying unqueued unit 0x%llx failed (%u)",
                        (unsigned long long)discovered->RegisterBase, destroyStatus);
            }
            continue;
        }

        g_bootIndexes[i] = bootIndex;
        DEBUG("ArchIommuDiscover: BCM2712 IOMMU at 0x%llx registered as boot unit %u",
               (unsigned long long)discovered->RegisterBase, bootIndex);
    }
}

oserr_t
ArchIommuResolvePci(
    _In_  const OSDmaRequester_t* requester,
    _Out_ DMAIOMMURoute_t*        routeOut)
{
    if (requester == NULL || routeOut == NULL) {
        return OS_EINVALPARAMS;
    }
    return OS_ENOTSUPPORTED;
}

oserr_t
ArchIommuResolveAcpiDevice(
    _In_  const char*           path,
    _Out_ OSFirmwareDmaRoute_t* routeOut)
{
    if (path == NULL || routeOut == NULL) {
        return OS_EINVALPARAMS;
    }

    memset(routeOut, 0, sizeof(OSFirmwareDmaRoute_t));
    routeOut->Status = OS_ENOTSUPPORTED;
    return OS_EOK;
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

    TRACE("ArchIommuResolveAcpiDomain: %s has no ACPI domain support on BCM2712", path);
    return OS_ENOTSUPPORTED;
}

oserr_t
ArchIommuResolveDeviceTree(
    _In_  uint32_t         phandle,
    _Out_ DMAIOMMURoute_t* routeOut)
{
    uint32_t                  unitIndex;
    enum SHMDeviceCachePolicy policy;
    DMAIOMMUUnit_t*           backend;
    oserr_t                   status;

    if (routeOut == NULL || phandle == 0 || phandle == UINT32_MAX) {
        return OS_EINVALPARAMS;
    }

    if (g_discoveryState != __BCM2712DiscoveryDone) {
        return OS_ENOENT;
    }

    status = BCM2712IommuLookupDevice(&g_discovery, phandle, &unitIndex, &policy);
    if (status != OS_EOK) {
        return status;
    }

    if (unitIndex >= g_discovery.UnitCount || g_bootIndexes[unitIndex] == __BCM2712_NO_BOOT_INDEX) {
        return OS_ENOTSUPPORTED;
    }

    status = DMAIOMMUBootUnitsGetStartedUnit(g_bootIndexes[unitIndex], &backend);
    if (status == OS_ENOENT) {
        return OS_ENOTSUPPORTED;
    }
    if (status != OS_EOK) {
        return status;
    }

    routeOut->Unit = backend;
    routeOut->HardwareID = 0;
    routeOut->AddressBase = g_discovery.Units[unitIndex].IovaOffset;
    routeOut->AddressLimit = g_discovery.Units[unitIndex].IovaOffset + BCM2712_IOMMU_ADDRESS_LIMIT;
    routeOut->CachePolicy = policy;
    return OS_EOK;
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

    // Discovery reads no property of the Device Tree that names such memory,
    // so the kernel knows of none for a device behind a BCM2712 unit.
    (void)capacity;
    *countOut = 0;
    return OS_EOK;
}
