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
 * Device Tree discovery for Broadcom BCM2712 IOMMU units, caches and consumer
 * routes.
 */

#include <debug.h>
#include <fdt/dma.h>
#include <fdt/reader.h>
#include <string.h>

#include "private.h"

#define __BCM2712_REQUIRED_IDENTITY_END 0x100000000ULL

static bool
__RangesOverlap(
    _In_ uint64_t aBase,
    _In_ uint64_t aLength,
    _In_ uint64_t bBase,
    _In_ uint64_t bLength)
{
    return aBase < bBase + bLength && bBase < aBase + aLength;
}

static oserr_t
__ReadCellsOrDefault(
    _In_  const DeviceTreeNode_t* node,
    _In_  const char*             name,
    _In_  uint32_t                defaultValue,
    _Out_ uint32_t*               cells)
{
    oserr_t status = DeviceTreeReadCell(node, name, cells);

    if (status == OS_ENOENT) {
        *cells = defaultValue;
        return OS_EOK;
    }
    return status;
}

static bool
__IsPciNode(
    _In_ const DeviceTreeNode_t* node)
{
    const char* type = node != NULL ? DeviceTreeReadString(node, "device_type") : NULL;

    return type != NULL && strcmp(type, "pci") == 0;
}

static oserr_t
__CheckNodeStrings(
    _In_ const DeviceTreeNode_t* node)
{
    oserr_t status;

    status = DeviceTreeCheckStrings(node, "compatible", true);
    if (status != OS_EOK) {
        return status;
    }

    status = DeviceTreeCheckStrings(node, "status", false);
    if (status != OS_EOK) {
        return status;
    }
    return DeviceTreeCheckStrings(node, "device_type", false);
}

static oserr_t
__ReadSingleRegister(
    _In_  const DeviceTreeNode_t* node,
    _In_  uint64_t                minLength,
    _Out_ uint64_t*               baseOut,
    _Out_ uint64_t*               lengthOut)
{
    uint64_t unusedBase;
    uint64_t unusedLength;
    oserr_t  status;

    status = DeviceTreeReadRegisterRaw(node, 1, &unusedBase, &unusedLength);
    if (status != OS_ENOENT) {
        return status == OS_EOK ? OS_ENOTSUPPORTED : status;
    }

    status = DeviceTreeReadRegister(node, 0, baseOut, lengthOut);
    if (status != OS_EOK) {
        return status == OS_ENOENT ? OS_ENOTSUPPORTED : status;
    }

    if (*baseOut == 0 || *lengthOut < minLength || (*baseOut & 3ULL) != 0 ||
        *baseOut > UINT64_MAX - (*lengthOut - 1ULL)) {
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

static bool
__BusMapsRamOneToOne(
    _In_ const DeviceTreeNode_t* bus)
{
    const DeviceTreeProperty_t* ranges = DeviceTreeGetProperty(bus, "dma-ranges");
    FdtDmaProperty_t            property = {
        .ChildFormat = FdtDmaAddressSimple,
        .ParentFormat = FdtDmaAddressSimple
    };
    FdtDmaBusWindows_t          windows;
    uint32_t                    i;
    bool                        coversLow4G = false;

    if (ranges != NULL) {
        property.Bytes = ranges->Value;
        property.Length = ranges->Length;
    }

    if (__ReadCellsOrDefault(bus, "#address-cells", 2, &property.ChildCells) != OS_EOK ||
        __ReadCellsOrDefault(bus->Parent, "#address-cells", 2, &property.ParentCells) != OS_EOK ||
        __ReadCellsOrDefault(bus, "#size-cells", 1, &property.SizeCells) != OS_EOK) {
        return false;
    }

    if (FdtDmaDecode(&property, &windows, NULL) != OS_EOK) {
        return false;
    }

    if (windows.State == FdtDmaPropertyIdentity) {
        return windows.ChildLimit >= __BCM2712_REQUIRED_IDENTITY_END - 1ULL;
    }

    if (windows.State != FdtDmaPropertyWindows) {
        return false;
    }

    for (i = 0; i < windows.Count; i++) {
        const FdtDmaWindow_t* window = &windows.Windows[i];

        if (window->ChildBase != window->ParentBase) {
            return false;
        }
        if (window->ChildBase == 0 && window->Length >= __BCM2712_REQUIRED_IDENTITY_END) {
            coversLow4G = true;
        }
    }
    return coversLow4G;
}

static bool
__CheckParentPathOneToOne(
    _In_ const DeviceTreeNode_t* device)
{
    const DeviceTreeNode_t* node;

    for (node = device->Parent; node != NULL; node = node->Parent) {
        const DeviceTreeProperty_t* compatible = DeviceTreeGetProperty(node, "compatible");
        FdtDmaNode_t                description = {
            .Compatible = compatible != NULL ? compatible->Value : NULL,
            .CompatibleLength = compatible != NULL ? compatible->Length : 0,
            .IsRoot = node->Parent == NULL,
            .IsPci = __IsPciNode(node),
            .ParentIsPci = __IsPciNode(node->Parent),
            .Disabled = !DeviceTreeIsEnabled(node),
            .HasIommus = DeviceTreeGetProperty(node, "iommus") != NULL,
            .HasIommuMap = DeviceTreeGetProperty(node, "iommu-map") != NULL,
            .HasDmaParent = DeviceTreeGetProperty(node, "dma-parent") != NULL,
            .HasDmaRanges = DeviceTreeGetProperty(node, "dma-ranges") != NULL,
            .HasMemoryRegion = DeviceTreeGetProperty(node, "memory-region") != NULL
        };

        if (!FdtDmaBusIsDirect(&description, NULL)) {
            return false;
        }

        if (node->Parent != NULL && !__BusMapsRamOneToOne(node)) {
            return false;
        }
    }
    return true;
}

static oserr_t
__ResolveCacheReference(
    _In_  const DeviceTree_t*       tree,
    _In_  const DeviceTreeNode_t*   unitNode,
    _In_  const DeviceTreeNode_t*   const cacheNodes[BCM2712_IOMMU_MAX_CACHES],
    _In_  uint32_t                  cacheCount,
    _In_  const char*               propertyName,
    _Out_ uint32_t*                 cacheIndexOut)
{
    uint32_t                phandle;
    const DeviceTreeNode_t* target;
    oserr_t                 status;

    *cacheIndexOut = UINT32_MAX;
    status = DeviceTreeReadCell(unitNode, propertyName, &phandle);
    if (status == OS_ENOENT) {
        return OS_ENOENT;
    }
    if (status != OS_EOK) {
        return OS_ENOTSUPPORTED;
    }

    target = DeviceTreeFindPhandle(tree, phandle);
    if (target == NULL || !DeviceTreeIsEnabled(target)) {
        return OS_ENOTSUPPORTED;
    }

    for (uint32_t i = 0; i < cacheCount; i++) {
        if (cacheNodes[i] == target) {
            *cacheIndexOut = i;
            return OS_EOK;
        }
    }
    return OS_ENOTSUPPORTED;
}

static oserr_t
__ReadUnitCache(
    _In_  const DeviceTree_t*       tree,
    _In_  const DeviceTreeNode_t*   unitNode,
    _In_  const DeviceTreeNode_t*   const cacheNodes[BCM2712_IOMMU_MAX_CACHES],
    _In_  uint32_t                  cacheCount,
    _Out_ uint32_t*                 cacheIndexOut)
{
    uint32_t mainlineIndex = UINT32_MAX;
    uint32_t downstreamIndex = UINT32_MAX;
    oserr_t  mainlineStatus;
    oserr_t  downstreamStatus;

    *cacheIndexOut = UINT32_MAX;

    mainlineStatus = __ResolveCacheReference(
        tree, unitNode, cacheNodes, cacheCount, "brcm,iommu-cache", &mainlineIndex);
    downstreamStatus = __ResolveCacheReference(
        tree, unitNode, cacheNodes, cacheCount, "cache", &downstreamIndex);

    if (mainlineStatus != OS_EOK && mainlineStatus != OS_ENOENT) {
        return OS_ENOTSUPPORTED;
    }
    if (downstreamStatus != OS_EOK && downstreamStatus != OS_ENOENT) {
        return OS_ENOTSUPPORTED;
    }

    if (mainlineStatus == OS_EOK && downstreamStatus == OS_EOK) {
        if (mainlineIndex != downstreamIndex) {
            return OS_ENOTSUPPORTED;
        }
        *cacheIndexOut = mainlineIndex;
        return OS_EOK;
    }

    if (mainlineStatus == OS_EOK) {
        *cacheIndexOut = mainlineIndex;
    } else if (downstreamStatus == OS_EOK) {
        *cacheIndexOut = downstreamIndex;
    }
    return OS_EOK;
}

static oserr_t
__ReadConsumerCachePolicy(
    _In_  const DeviceTreeNode_t*   device,
    _Out_ enum SHMDeviceCachePolicy* policyOut)
{
    const DeviceTreeNode_t* node;

    *policyOut = SHMDeviceCacheNonCoherent;
    for (node = device; node != NULL; node = node->Parent) {
        bool    coherent = false;
        bool    nonCoherent = false;
        oserr_t status;

        status = DeviceTreeReadBoolean(node, "dma-coherent", &coherent);
        if (status != OS_EOK) {
            return status;
        }

        status = DeviceTreeReadBoolean(node, "dma-noncoherent", &nonCoherent);
        if (status != OS_EOK) {
            return status;
        }

        if (coherent && nonCoherent) {
            return OS_EINVALPARAMS;
        }

        if (coherent) {
            *policyOut = SHMDeviceCacheCoherent;
            return OS_EOK;
        }
        if (nonCoherent) {
            *policyOut = SHMDeviceCacheNonCoherent;
            return OS_EOK;
        }
    }
    return OS_EOK;
}

static bool
__WindowOverlapsAny(
    _In_ const BCM2712IommuDiscovery_t* discovery,
    _In_ uint64_t                       base,
    _In_ uint64_t                       length)
{
    for (uint32_t i = 0; i < discovery->CacheCount; i++) {
        if (__RangesOverlap(base, length, discovery->Caches[i].RegisterBase,
                            discovery->Caches[i].RegisterLength)) {
            return true;
        }
    }
    for (uint32_t i = 0; i < discovery->UnitCount; i++) {
        if (__RangesOverlap(base, length, discovery->Units[i].RegisterBase,
                            discovery->Units[i].RegisterLength)) {
            return true;
        }
    }
    return false;
}

// The enabled devices with a usable route to one unit, counted during pass 3.
// The first two are kept by node so the log line can name them.
typedef struct __BCM2712UnitUsers {
    uint32_t                Count;
    const DeviceTreeNode_t* First;
    const DeviceTreeNode_t* Second;
} __BCM2712UnitUsers_t;

static void
__AddUnitUser(
    _InOut_ __BCM2712UnitUsers_t*  users,
    _In_    const DeviceTreeNode_t* device)
{
    if (users->Count == 0) {
        users->First = device;
    } else if (users->Count == 1U) {
        users->Second = device;
    }
    users->Count++;
}

// One line for a unit that is not started because more than one device can
// use it. It names the unit, its first two users and how many there are.
static void
__LogManyUsers(
    _In_ const DeviceTreeNode_t*     unitNode,
    _In_ const __BCM2712UnitUsers_t* users)
{
    WARNING("BCM2712 DT: IOMMU %s is not started, it has %u users (%s, %s%s). One unit serves one "
            "domain, so these devices get no DMA",
            unitNode->Name, users->Count, users->First->Name, users->Second->Name,
            users->Count > 2U ? " and more" : "");
}

oserr_t
BCM2712IommuDiscoverTree(
    _In_  const DeviceTree_t*      tree,
    _Out_ BCM2712IommuDiscovery_t* discoveryOut)
{
    const DeviceTreeNode_t* cacheNodes[BCM2712_IOMMU_MAX_CACHES] = { 0 };
    const DeviceTreeNode_t* unitNodes[BCM2712_IOMMU_MAX_UNITS] = { 0 };
    __BCM2712UnitUsers_t    unitUsers[BCM2712_IOMMU_MAX_UNITS] = { 0 };
    const DeviceTreeNode_t* node;

    if (tree == NULL || tree->Root == NULL || discoveryOut == NULL) {
        return OS_EINVALPARAMS;
    }

    memset(discoveryOut, 0, sizeof(BCM2712IommuDiscovery_t));

    // Pass 1: collect all enabled brcm,bcm2712-iommuc cache controllers.
    for (node = tree->Nodes; node != NULL; node = node->NextNode) {
        uint64_t base;
        uint64_t length;
        oserr_t  status;

        if (__CheckNodeStrings(node) != OS_EOK) {
            return OS_EINVALPARAMS;
        }
        if (!DeviceTreeIsEnabled(node) || !DeviceTreeIsCompatible(node, "brcm,bcm2712-iommuc")) {
            continue;
        }
        if (discoveryOut->CacheCount == BCM2712_IOMMU_MAX_CACHES) {
            return OS_ENOTSUPPORTED;
        }

        status = __ReadSingleRegister(node, BCM2712_CACHE_WINDOW_MIN, &base, &length);
        if (status != OS_EOK) {
            continue;
        }
        if (__WindowOverlapsAny(discoveryOut, base, length)) {
            return OS_EINVALPARAMS;
        }

        cacheNodes[discoveryOut->CacheCount] = node;
        discoveryOut->Caches[discoveryOut->CacheCount].RegisterBase = base;
        discoveryOut->Caches[discoveryOut->CacheCount].RegisterLength = length;
        discoveryOut->CacheCount++;
    }

    // Pass 2: collect all enabled brcm,bcm2712-iommu units. Every unit keeps
    // its register window even if skipped or unsupported so sibling checks on a
    // shared iommuc see all units.
    for (node = tree->Nodes; node != NULL; node = node->NextNode) {
        BCM2712IommuDiscoveredUnit_t* unit;
        uint32_t                      iommuCells;
        uint64_t                      base;
        uint64_t                      length;
        oserr_t                       status;

        if (!DeviceTreeIsEnabled(node) || !DeviceTreeIsCompatible(node, "brcm,bcm2712-iommu")) {
            continue;
        }
        if (discoveryOut->UnitCount == BCM2712_IOMMU_MAX_UNITS) {
            return OS_ENOTSUPPORTED;
        }

        status = __ReadSingleRegister(node, BCM2712_IOMMU_WINDOW_MIN, &base, &length);
        if (status != OS_EOK) {
            return status;
        }
        if (__WindowOverlapsAny(discoveryOut, base, length)) {
            return OS_EINVALPARAMS;
        }

        unitNodes[discoveryOut->UnitCount] = node;
        unit = &discoveryOut->Units[discoveryOut->UnitCount++];
        unit->RegisterBase = base;
        unit->RegisterLength = length;
        unit->CacheIndex = UINT32_MAX;
        unit->Status = BCM2712IommuNodeEligible;

        status = __ReadUnitCache(tree, node, cacheNodes, discoveryOut->CacheCount, &unit->CacheIndex);
        if (status != OS_EOK) {
            unit->Status = BCM2712IommuNodeUnsupported;
            continue;
        }

        if (DeviceTreeGetProperty(node, "dma-iova-offset") != NULL) {
            unit->Status = BCM2712IommuNodeSkipped;
            continue;
        }

        status = DeviceTreeReadCell(node, "#iommu-cells", &iommuCells);
        if (status != OS_EOK || iommuCells != 0) {
            unit->Status = BCM2712IommuNodeUnsupported;
            continue;
        }

        if (DeviceTreeGetProperty(node, "iommus") != NULL ||
            DeviceTreeGetProperty(node, "iommu-map") != NULL ||
            DeviceTreeGetProperty(node, "dma-parent") != NULL ||
            DeviceTreeGetProperty(node, "memory-region") != NULL ||
            !__CheckParentPathOneToOne(node)) {
            unit->Status = BCM2712IommuNodeUnsupported;
        }
    }

    // Record sibling units per shared cache so Start refuses to touch iommuc
    // while another unit sharing that cache is translating.
    for (uint32_t i = 0; i < discoveryOut->UnitCount; i++) {
        BCM2712IommuDiscoveredUnit_t* unit = &discoveryOut->Units[i];

        if (unit->CacheIndex == UINT32_MAX) {
            continue;
        }

        for (uint32_t j = 0; j < discoveryOut->UnitCount; j++) {
            const BCM2712IommuDiscoveredUnit_t* other = &discoveryOut->Units[j];

            if (i == j || other->CacheIndex != unit->CacheIndex) {
                continue;
            }
            if (unit->SiblingCount == BCM2712_IOMMU_MAX_SIBLINGS) {
                unit->Status = BCM2712IommuNodeUnsupported;
                break;
            }
            unit->Siblings[unit->SiblingCount++] = (BCM2712IommuSibling_t) {
                .RegisterBase = other->RegisterBase,
                .RegisterLength = other->RegisterLength
            };
        }
    }

    // Pass 3: match consumer devices referencing a discovered unit.
    for (node = tree->Nodes; node != NULL; node = node->NextNode) {
        const DeviceTreeProperty_t* iommus = DeviceTreeGetProperty(node, "iommus");
        const DeviceTreeNode_t*     target;
        uint32_t                    targetPhandle;
        uint32_t                    unitIndex = UINT32_MAX;
        enum SHMDeviceCachePolicy   policy = SHMDeviceCacheNonCoherent;
        oserr_t                     routeStatus = OS_EOK;

        if (!DeviceTreeIsEnabled(node) || iommus == NULL) {
            continue;
        }
        if (iommus->Length < 4U || (iommus->Length % 4U) != 0) {
            continue;
        }

        targetPhandle = FdtReadBe32(iommus->Value);
        target = DeviceTreeFindPhandle(tree, targetPhandle);
        if (target == NULL) {
            continue;
        }

        for (uint32_t i = 0; i < discoveryOut->UnitCount; i++) {
            if (unitNodes[i] == target) {
                unitIndex = i;
                break;
            }
        }
        if (unitIndex == UINT32_MAX) {
            continue;
        }

        if (node->Phandle == 0 || node->Phandle == UINT32_MAX) {
            WARNING("BCM2712 DT: node %s uses iommu without a valid phandle", node->Name);
            continue;
        }

        if (discoveryOut->DeviceCount == BCM2712_IOMMU_MAX_DEVICES) {
            return OS_ENOTSUPPORTED;
        }

        if (iommus->Length != 4U ||
            __IsPciNode(node) ||
            DeviceTreeGetProperty(node, "iommu-map") != NULL ||
            DeviceTreeGetProperty(node, "dma-parent") != NULL ||
            DeviceTreeGetProperty(node, "memory-region") != NULL ||
            !__CheckParentPathOneToOne(node)) {
            routeStatus = OS_ENOTSUPPORTED;
        } else {
            routeStatus = __ReadConsumerCachePolicy(node, &policy);
        }

        discoveryOut->Devices[discoveryOut->DeviceCount++] = (BCM2712IommuDeviceRoute_t) {
            .Phandle = node->Phandle,
            .UnitIndex = unitIndex,
            .CachePolicy = policy,
            .Status = routeStatus
        };

        if (routeStatus == OS_EOK &&
            discoveryOut->Units[unitIndex].Status == BCM2712IommuNodeEligible) {
            __AddUnitUser(&unitUsers[unitIndex], node);
        }
    }

    // Start a unit only when exactly one device can use it. A unit with no
    // user is never touched (design section 6.5, step 4). A unit has one page
    // table and one hardware ID, so it serves one domain (section 6.4), and
    // deviced creates one domain per device. A unit with more users (iommu2
    // in the shipped trees) waits for shared domains (section 15). Its users
    // get OS_ENOTSUPPORTED below, and deviced publishes them without DMA.
    for (uint32_t i = 0; i < discoveryOut->UnitCount; i++) {
        if (discoveryOut->Units[i].Status != BCM2712IommuNodeEligible) {
            continue;
        }

        if (unitUsers[i].Count == 0) {
            discoveryOut->Units[i].Status = BCM2712IommuNodeSkipped;
        } else if (unitUsers[i].Count > 1U) {
            __LogManyUsers(unitNodes[i], &unitUsers[i]);
            discoveryOut->Units[i].Status = BCM2712IommuNodeManyUsers;
        }
    }

    for (uint32_t i = 0; i < discoveryOut->DeviceCount; i++) {
        uint32_t idx = discoveryOut->Devices[i].UnitIndex;

        if (discoveryOut->Units[idx].Status != BCM2712IommuNodeEligible &&
            discoveryOut->Devices[i].Status == OS_EOK) {
            discoveryOut->Devices[i].Status = OS_ENOTSUPPORTED;
        }
    }
    return OS_EOK;
}

oserr_t
BCM2712IommuLookupDevice(
    _In_  const BCM2712IommuDiscovery_t* discovery,
    _In_  uint32_t                       phandle,
    _Out_ uint32_t*                      unitIndexOut,
    _Out_ enum SHMDeviceCachePolicy*     cachePolicyOut)
{
    if (discovery == NULL || unitIndexOut == NULL || cachePolicyOut == NULL ||
        phandle == 0 || phandle == UINT32_MAX) {
        return OS_EINVALPARAMS;
    }

    for (uint32_t i = 0; i < discovery->DeviceCount; i++) {
        const BCM2712IommuDeviceRoute_t* device = &discovery->Devices[i];

        if (device->Phandle != phandle) {
            continue;
        }
        if (device->Status != OS_EOK) {
            return device->Status;
        }
        *unitIndexOut = device->UnitIndex;
        *cachePolicyOut = device->CachePolicy;
        return OS_EOK;
    }
    return OS_ENOENT;
}
