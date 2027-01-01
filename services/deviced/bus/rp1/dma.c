/**
 * MollenOS
 *
 * Copyright (C) Philip Meulengracht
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

//#define __TRACE
#include <bus/rp1/dma.h>
#include <bus/rp1/bus.h>
#include <bus/rp1/rp1.h>
#include <bus/pci/device.h>
#include <firmware/bindings/dma.h>
#include <os/syslog.h>

oserr_t
Rp1GetDmaDescription(
    _In_  const struct PciDevice*   parent,
    _In_  uint32_t                  childNode,
    _Out_ struct PciDmaDescription* description)
{
    const struct Rp1Bus*     bus;
    const struct Rp1Child*   child;
    struct PciDmaDescription result;
    oserr_t                  status;

    TRACE("Rp1GetDmaDescription(parent=%p, child=%u)", parent, childNode);
    // The parent must have an RP1 attachment containing the requested child.
    
    if (parent == NULL || description == NULL) {
        ERROR("Rp1GetDmaDescription: missing parent or output");
        return OS_EINVALPARAMS;
    }
    
    if (parent->Handler != &g_rp1PciHandler || parent->Attachment == NULL) {
        WARNING("Rp1GetDmaDescription: parent has no RP1 attachment");
        return OS_ENOTSUPPORTED;
    }
    
    bus = parent->Attachment;
    for (child = bus->Children; child != NULL; child = child->Next) {
        if (child->Firmware.NodeOffset == childNode) {
            break;
        }
    }
    if (child == NULL) {
        WARNING("Rp1GetDmaDescription: child %u is not in the parent inventory", childNode);
        return OS_ENOENT;
    }

    // Start with the PCI host's configured inbound DMA windows, then apply the
    // child's RP1 firmware mappings to obtain the complete DMA address map.
    status = PciHostGetDmaDescription(parent->Host, &result);
    if (status != OS_EOK) {
        WARNING("Rp1GetDmaDescription: host DMA unavailable for child %u (%u)",
            childNode, status);
        return status;
    }
    
    status = FdtComposeRp1Dma(bus->Host, childNode, &result.Map, &result.Map);
    if (status != OS_EOK) {
        WARNING("Rp1GetDmaDescription: child %u DMA path unavailable (%u)",
            childNode, status);
        return status;
    }

    // RP1 requires software cache maintenance even when the PCI host is coherent.
    // Leave the policy unknown if the host's cache requirements are unavailable.
    if (result.CachePolicy != DmDmaCacheUnknown) {
        result.CachePolicy = DmDmaCacheNonCoherent;
    }
    
    *description = result;
    TRACE("Rp1GetDmaDescription: child %u has %u ranges, cache policy %u",
        childNode, result.Map.Count, result.CachePolicy);
    return OS_EOK;
}

oserr_t
Rp1ChildHasTranslatedDma(
    _In_ const struct FdtPciHost* host,
    _In_ uint32_t                 childNode)
{
    uint32_t              phandle = 0;
    uint32_t              iommuPhandle = 0;
    enum DmDmaCachePolicy cachePolicy = DmDmaCacheUnknown;
    oserr_t               status;

    if (host == NULL || host->Tree == NULL) {
        return OS_ENOENT;
    }

    status = FdtPlatformTranslatedDma(host->Tree, childNode, &phandle, &cachePolicy);
    if (status != OS_EOK) {
        return status;
    }

    status = FdtPlatformIommuGroup(host->Tree, childNode, &iommuPhandle);
    if (status == OS_ENOENT) {
        return OS_ENOTSUPPORTED;
    }
    if (status != OS_EOK) {
        return status;
    }
    return iommuPhandle != 0 ? OS_EOK : OS_ENOTSUPPORTED;
}

oserr_t
Rp1DescribeTranslatedDma(
    _In_  const struct Rp1Child* child,
    _Out_ DmDmaDescription_t*    description)
{
    const struct Rp1Bus*   bus;
    const struct Rp1Child* other;
    DmDmaDescription_t     result = { 0 };
    uint32_t               phandle = 0;
    uint32_t               iommuPhandle = 0;
    enum DmDmaCachePolicy  cachePolicy = DmDmaCacheUnknown;
    oserr_t                status;

    if (child == NULL || description == NULL) {
        return OS_EINVALPARAMS;
    }

    bus = child->Bus;
    if (bus == NULL || bus->Host == NULL || bus->Host->Tree == NULL) {
        return OS_ENOENT;
    }

    status = FdtPlatformTranslatedDma(
        bus->Host->Tree,
        child->Firmware.NodeOffset,
        &phandle,
        &cachePolicy
    );
    if (status != OS_EOK) {
        return status;
    }

    status = FdtPlatformIommuGroup(bus->Host->Tree, child->Firmware.NodeOffset, &iommuPhandle);
    if (status == OS_ENOENT) {
        return OS_ENOTSUPPORTED;
    } else if (status != OS_EOK) {
        ERROR("Rp1DescribeTranslatedDma: child %u FdtPlatformIommuGroup failed: %u",
              child->Firmware.NodeOffset, status);
        return status;
    }
    
    if (iommuPhandle == 0) {
        return OS_ENOTSUPPORTED;
    }

    if (bus->Parent == NULL || bus->Parent->DeviceId == UUID_INVALID ||
        child->DeviceId == UUID_INVALID) {
        return OS_EBUSY;
    }

    // All RP1 children sharing one #iommu-cells = <0> IOMMU form one shared
    // domain. HostId stays the RP1 PCI function's registry ID, matching direct
    // RP1 children.
    result.HostId = bus->Parent->DeviceId;
    result.RouteKind = DmDmaRouteKindTranslated;
    result.RequesterKind = DmDmaRequesterDeviceTree;
    result.Segment = 0;
    result.RequesterId = phandle;
    result.AddressLimit = UINT64_MAX;
    result.CachePolicy = cachePolicy;

    for (other = bus->Children; other != NULL; other = other->Next) {
        uint32_t              otherIommu = 0;
        uint32_t              otherPhandle = 0;
        enum DmDmaCachePolicy otherPolicy = DmDmaCacheUnknown;

        if (other == child) {
            continue;
        }

        status = FdtPlatformIommuGroup(bus->Host->Tree, other->Firmware.NodeOffset, &otherIommu);
        if (status == OS_ENOENT || (status == OS_EOK && otherIommu != iommuPhandle)) {
            continue;
        }
        if (status != OS_EOK) {
            ERROR("Rp1DescribeTranslatedDma: sibling %u group check failed: %u",
                  other->Firmware.NodeOffset, status);
            return status;
        }

        if (other->DeviceId == UUID_INVALID) {
            return OS_EBUSY;
        }

        status = FdtPlatformTranslatedDma(
            bus->Host->Tree,
            other->Firmware.NodeOffset,
            &otherPhandle,
            &otherPolicy
        );
        if (status != OS_EOK) {
            ERROR("Rp1DescribeTranslatedDma: sibling %u translated DMA failed: %u",
                  other->Firmware.NodeOffset, status);
            return status;
        }

        if (otherPolicy != cachePolicy) {
            ERROR("Rp1DescribeTranslatedDma: sibling %u cache policy %u disagrees with %u",
                  other->Firmware.NodeOffset, otherPolicy, cachePolicy);
            return OS_ENOTSUPPORTED;
        }

        status = FdtPlatformAddGroupMember(&result, child->DeviceId, other->DeviceId, otherPhandle);
        if (status != OS_EOK) {
            ERROR("Rp1DescribeTranslatedDma: adding sibling %u to child %u failed: %u",
                  other->Firmware.NodeOffset, child->Firmware.NodeOffset, status);
            return status;
        }
    }

    *description = result;
    return OS_EOK;
}
