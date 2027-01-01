/**
 * Copyright 2026, Philip Meulengracht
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
 * Device Tree DMA helpers for deviced firmware parsing
 */

//#define __TRACE
#include <firmware/bindings/board-dma.h>
#include <firmware/bindings/dma.h>
#include <firmware/bindings/pci.h>
#include <firmware/tree/resources.h>
#include <firmware/tree/tree.h>
#include <os/syslog.h>

// Known PCI hosts sometimes omit device_type = "pci". Fall back to the
// compatible-string check used during PCI host enumeration.
static bool
__DmaNodeIsPci(
    _In_ const struct FdtResources* node)
{
    enum FdtPciHostType type;

    return node != NULL && (node->IsPci || FdtPciHostType(&node->View, &type));
}

void
FdtDescribeDmaNode(
    _In_  const struct FdtResources* node,
    _In_  const struct FdtResources* parent,
    _Out_ FdtDmaNode_t*              description)
{
    uint32_t    compatibleLength;
    uint32_t    length;
    const void* compatible = FdtProperty(&node->View, "compatible", &compatibleLength);

    *description = (FdtDmaNode_t) {
        .Compatible = compatible,
        .CompatibleLength = compatible != NULL ? compatibleLength : 0,
        .IsRoot = parent == NULL,
        .IsPci = __DmaNodeIsPci(node),
        .ParentIsPci = __DmaNodeIsPci(parent),
        .Disabled = node->Disabled || node->ParentDisabled,
        .HasIommus = FdtProperty(&node->View, "iommus", &length) != NULL,
        .HasIommuMap = FdtProperty(&node->View, "iommu-map", &length) != NULL,
        .HasDmaParent = FdtProperty(&node->View, "dma-parent", &length) != NULL,
        .HasDmaRanges = node->DmaRanges != NULL,
        .HasMemoryRegion = FdtProperty(&node->View, "memory-region", &length) != NULL
    };
}

// Logs why FdtDmaDecode rejected the property of one bus. Every message names
// the node, so the failing bus can be found in the device tree.
static void
__LogDecodeFault(
    _In_ const struct FdtResources* bus,
    _In_ const FdtDmaFault_t*       fault,
    _In_ oserr_t                    status)
{
    switch (fault->Kind) {
        case FdtDmaFaultChildFormat:
            WARNING("FdtDecodeDmaRanges: node %u child address format unsupported (%u cells, %u)",
                bus->NodeOffset, bus->AddressCells, status);
            break;
        case FdtDmaFaultParentFormat:
            WARNING("FdtDecodeDmaRanges: node %u parent address format unsupported (%u cells, %u)",
                bus->NodeOffset, bus->ParentAddressCells, status);
            break;
        case FdtDmaFaultSizeCells:
            WARNING("FdtDecodeDmaRanges: node %u size cell count %u unsupported",
                bus->NodeOffset, bus->SizeCells);
            break;
        case FdtDmaFaultMissingBytes:
            ERROR("FdtDecodeDmaRanges: node %u lacks DMA property bytes", bus->NodeOffset);
            break;
        case FdtDmaFaultTruncatedWindow:
            ERROR("FdtDecodeDmaRanges: node %u has a truncated DMA window", bus->NodeOffset);
            break;
        case FdtDmaFaultTooManyWindows:
            WARNING("FdtDecodeDmaRanges: node %u has too many DMA windows (%u)",
                bus->NodeOffset, fault->Count);
            break;
        case FdtDmaFaultChildAddress:
            WARNING("FdtDecodeDmaRanges: node %u window %u child address unsupported (%u)",
                bus->NodeOffset, fault->Window, status);
            break;
        case FdtDmaFaultParentAddress:
            WARNING("FdtDecodeDmaRanges: node %u window %u parent address unsupported (%u)",
                bus->NodeOffset, fault->Window, status);
            break;
        case FdtDmaFaultParentExtent:
            ERROR("FdtDecodeDmaRanges: node %u window %u exceeds parent address space",
                bus->NodeOffset, fault->Window);
            break;
        case FdtDmaFaultChildExtent:
            ERROR("FdtDecodeDmaRanges: node %u window %u has an invalid extent",
                bus->NodeOffset, fault->Window);
            break;
        case FdtDmaFaultOverlap:
            ERROR("FdtDecodeDmaRanges: node %u windows %u and %u overlap",
                bus->NodeOffset, fault->Window, fault->OtherWindow);
            break;
        case FdtDmaFaultNone:
            ERROR("FdtDecodeDmaRanges: node %u DMA ranges rejected (%u)", bus->NodeOffset, status);
            break;
    }
}

oserr_t
FdtDecodeDmaRanges(
    _In_  const struct FdtResources* bus,
    _In_  enum FdtDmaAddressFormat   childFormat,
    _In_  enum FdtDmaAddressFormat   parentFormat,
    _Out_ FdtDmaBusWindows_t*        windows)
{
    FdtDmaProperty_t property;
    FdtDmaFault_t    fault = { FdtDmaFaultNone };
    oserr_t          status;

    TRACE("FdtDecodeDmaRanges(bus=%p, childFormat=%u, parentFormat=%u)",
        bus, childFormat, parentFormat);
    if (bus == NULL || windows == NULL) {
        ERROR("FdtDecodeDmaRanges: missing bus or output");
        return OS_EINVALPARAMS;
    }

    if (bus->Malformed || bus->ParentMalformed) {
        ERROR("FdtDecodeDmaRanges: node %u has malformed parent nodes", bus->NodeOffset);
        return OS_EINVALPARAMS;
    }

    property = (FdtDmaProperty_t) {
        .Bytes = bus->DmaRanges,
        .Length = bus->DmaRangesLength,
        .ChildCells = bus->AddressCells,
        .ParentCells = bus->ParentAddressCells,
        .SizeCells = bus->SizeCells,
        .ChildFormat = childFormat,
        .ParentFormat = parentFormat
    };

    status = FdtDmaDecode(&property, windows, &fault);
    if (status != OS_EOK) {
        __LogDecodeFault(bus, &fault, status);
        return status;
    }

    TRACE("FdtDecodeDmaRanges: node %u state %u, %u windows",
        bus->NodeOffset, windows->State, windows->Count);
    return OS_EOK;
}

oserr_t
FdtPciDmaMap(
    _In_  const struct FdtPciHost* host,
    _Out_ FdtDmaMap_t*        parent)
{
    oserr_t     status;
    FdtDmaMap_t all = { 0 };
    FdtDmaMap_t ram = { 0 };

    FdtDmaBusWindows_t identity = {
        .State = FdtDmaPropertyIdentity,
        .ChildLimit = UINT64_MAX
    };

    TRACE("FdtPciDmaMap(host=%p)", host);
    // The DMA map can be requested before hardware setup.
    if (host == NULL || parent == NULL) {
        ERROR("FdtPciDmaMap: missing host or output");
        return OS_EINVALPARAMS;
    }
    
    if (host->DmaWindowCount > sizeof(host->DmaWindows) / sizeof(host->DmaWindows[0])) {
        WARNING("FdtPciDmaMap: domain %u window count %u exceeds capacity",
            host->Segment, host->DmaWindowCount);
        return OS_ENOTSUPPORTED;
    }
    
    for (uint32_t i = 0; i < host->DmaWindowCount; i++) {
        const struct FdtPciWindow* window = &host->DmaWindows[i];
        if (window->Space != FdtPciSpaceMemory32 && window->Space != FdtPciSpaceMemory64) {
            WARNING("FdtPciDmaMap: domain %u window %u is not memory", host->Segment, i);
            return OS_ENOTSUPPORTED;
        }
        
        if (FDT_PCI_SPACE_FROM_ATTRIBUTES(window->Attributes) != window->Space ||
            (window->Attributes & ~FDT_DMA_PCI_VALID_FLAGS)) {
            WARNING("FdtPciDmaMap: domain %u window %u attributes 0x%x unsupported",
                host->Segment, i, window->Attributes);
            return OS_ENOTSUPPORTED;
        }
        
        all.Ranges[all.Count++] = (FdtDmaRange_t) {
            .DeviceBase = window->BusBase,
            .PhysicalBase = window->PhysicalBase,
            .Length = window->Length
        };
    }
    
    // Run an identity pass over every PCI window first to catch invalid extents
    // or overlaps. Even if a peer or MSI window gets filtered out later, an
    // overlap with RAM leaves the device address ambiguous in hardware.
    status = FdtDmaCompose(&identity, &all, &all);
    if (status != OS_EOK) {
        WARNING("FdtPciDmaMap: domain %u DMA windows rejected (%u)", host->Segment, status);
        return status;
    }
    
    for (uint32_t i = 0; i < host->DmaWindowCount; i++) {
        const struct FdtPciWindow* window = &host->DmaWindows[i];
        if (window->Kind != FdtDmaWindowRam) {
            continue;
        }

        ram.Ranges[ram.Count++] = (FdtDmaRange_t) {
            .DeviceBase = window->BusBase,
            .PhysicalBase = window->PhysicalBase,
            .Length = window->Length
        };
    }
    if (ram.Count == 0) {
        WARNING("FdtPciDmaMap: domain %u has no RAM windows", host->Segment);
        return OS_ENOENT;
    }
    
    // Run a second identity pass on the RAM-only list so the output is sorted
    // by bus address and written to parent only when everything succeeds.
    status = FdtDmaCompose(&identity, &ram, parent);
    if (status != OS_EOK) {
        WARNING("FdtPciDmaMap: domain %u RAM map rejected (%u)", host->Segment, status);
        return status;
    }
    
    TRACE("FdtPciDmaMap: domain %u has %u RAM ranges", host->Segment, parent->Count);
    return OS_EOK;
}

/**
 * @brief Collects physical RAM ranges and the first error from the tree walk.
 * The visitor cannot return an error. Status stops collection after a failure,
 * which FdtPlatformDma reports once the walk finishes.
 */
struct __PlatformRam {
    FdtDmaMap_t Map;
    oserr_t     Status;
};

static void
__PlatformCollectRam(
    _In_    const struct FdtResources* nodes,
    _In_    int                        depth,
    _InOut_ void*                      context)
{
    struct __PlatformRam*      ram = context;
    const struct FdtResources* node = &nodes[depth];
    uint32_t                   stride;

    // The tree walk visits every node. Collect only enabled memory nodes.
    if (!node->IsMemory || node->Disabled || node->ParentDisabled) {
        return;
    }
    
    // After the first error, skip remaining nodes. The walk itself cannot stop.
    if (ram->Status != OS_EOK) {
        return;
    }
    
    // A memory node needs a parent to supply its address and size cell counts.
    // Reject memory at the root.
    if (!depth || node->Malformed || node->ParentMalformed) {
        ERROR("__PlatformCollectRam: memory node %u is at the root or malformed",
              node->NodeOffset);
        ram->Status = OS_EINVALPARAMS;
        return;
    }
    
    // Each memory reg entry uses its parent's address and size cell counts.
    // Require whole entries before walking the property in fixed-size steps.
    stride = (node->ParentAddressCells + node->ParentSizeCells) * 4;
    if (!stride || !node->RegLength || node->RegLength % stride) {
        ERROR("__PlatformCollectRam: memory node %u has reg length %u for a stride of %u",
              node->NodeOffset, node->RegLength, stride);
        ram->Status = OS_EINVALPARAMS;
        return;
    }

    for (uint32_t i = 0; i < node->RegLength / stride; i++) {
        uint64_t base;
        uint64_t length;

        ram->Status = FdtRawRegister(node, i, &base, &length);
        if (ram->Status != OS_EOK) {
            ERROR("__PlatformCollectRam: memory node %u range %u cannot be read (%u)",
                  node->NodeOffset, i, ram->Status);
            return;
        }
        
        // Resolve physical CPU addresses first. Bus-specific DMA addresses
        // are derived later, when the device's parent path is known.
        if (!length || length - 1 > UINT64_MAX - base ||
            !FdtTranslateAddress(nodes, depth - 1, length, &base, 0)) {
            ERROR("__PlatformCollectRam: memory node %u range %u cannot be translated",
                  node->NodeOffset, i);
            ram->Status = OS_EINVALPARAMS;
            return;
        }

        if (ram->Map.Count == FDT_DMA_MAX_RANGES) {
            ERROR("__PlatformCollectRam: memory node %u exceeds the %u range limit",
                  node->NodeOffset, (uint32_t)FDT_DMA_MAX_RANGES);
            ram->Status = OS_ENOTSUPPORTED;
            return;
        }

        ram->Map.Ranges[ram->Map.Count++] = (FdtDmaRange_t) { 
            base,
            base,
            length
        };
    }
}

// Logs why a node on the path from the device to the root cannot do direct
// DMA, and returns the status for it: OS_ENOENT for a disabled node,
// OS_ENOTSUPPORTED for every other known reason. An unknown reason returns
// OS_EOK, and the walk goes on as it always has.
static oserr_t
__PlatformDmaIndirect(
    _In_ uint32_t                   node,
    _In_ const struct FdtResources* resource,
    _In_ enum FdtDmaIndirectReason  reason)
{
    switch (reason) {
        case FdtDmaIndirectDisabled:
            TRACE("__PlatformDmaIndirect: node %u or one of its parents is disabled (seen at node %u)",
                  node, resource->NodeOffset);
            return OS_ENOENT;
        case FdtDmaIndirectIommu:
            ERROR("__PlatformDmaIndirect: node %u is translated by an IOMMU at node %u",
                  node, resource->NodeOffset);
            return OS_ENOTSUPPORTED;
        case FdtDmaIndirectDmaParent:
            ERROR("__PlatformDmaIndirect: node %u uses dma-parent at node %u",
                  node, resource->NodeOffset);
            return OS_ENOTSUPPORTED;
        case FdtDmaIndirectMemoryRegion:
            ERROR("__PlatformDmaIndirect: node %u uses memory-region at node %u",
                  node, resource->NodeOffset);
            return OS_ENOTSUPPORTED;
        case FdtDmaIndirectFirmwareBus:
        case FdtDmaIndirectNotSimpleBus:
            ERROR("__PlatformDmaIndirect: node %u has a non simple-bus parent %u",
                  node, resource->NodeOffset);
            return OS_ENOTSUPPORTED;
        case FdtDmaIndirectPci:
            ERROR("__PlatformDmaIndirect: node %u is or sits below PCI node %u",
                  node, resource->NodeOffset);
            return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

// Walks up from the device to the root and checks that every node on the
// path allows direct DMA. pathNodes receives the path, the device at index 0
// and the root at index count - 1.
static oserr_t
__PlatformDmaPath(
    _In_  const struct FdtTree*      tree,
    _In_  uint32_t                   node,
    _In_  const struct FdtResources* resource,
    _Out_ const struct FdtResources* pathNodes[FDT_MAX_DEPTH],
    _Out_ uint32_t*                  countOut)
{
    uint32_t count = 0;
    oserr_t  status;

    // PCI and IOMMU paths need separate setup that simple-bus dma-ranges
    // cannot describe.
    while (resource != NULL) {
        const struct FdtResources* parent;
        enum FdtDmaIndirectReason  reason;
        FdtDmaNode_t               description;
        bool                       direct;

        if (count == FDT_MAX_DEPTH) {
            ERROR("__PlatformDmaPath: node %u is nested deeper than %u levels",
                  node, (uint32_t)FDT_MAX_DEPTH);
            return OS_EINVALPARAMS;
        }

        if (resource->Malformed || resource->ParentMalformed) {
            ERROR("__PlatformDmaPath: node %u has a malformed parent %u",
                  node, resource->NodeOffset);
            return OS_EINVALPARAMS;
        }

        // count == 0 is the leaf device itself, which is checked with
        // FdtDmaDeviceIsDirect. Every node above it (count > 0) is a bus and
        // must pass FdtDmaBusIsDirect (simple-bus below root, never PCI).
        parent = FdtTreeParent(tree, resource->NodeOffset);
        FdtDescribeDmaNode(resource, parent, &description);
        direct = count == 0 ? FdtDmaDeviceIsDirect(&description, &reason) :
                              FdtDmaBusIsDirect(&description, &reason);
        if (!direct) {
            status = __PlatformDmaIndirect(node, resource, reason);
            if (status != OS_EOK) {
                return status;
            }
        }

        pathNodes[count++] = resource;
        resource = parent;
    }

    *countOut = count;
    return OS_EOK;
}

// Collects the RAM ranges from the /memory nodes and composes them with the
// identity bus window. Bus windows can also cover device registers or empty
// address space, which cannot hold DMA data.
static oserr_t
__PlatformDmaRam(
    _In_    const struct FdtTree* tree,
    _In_    uint32_t              node,
    _InOut_ FdtDmaBusWindows_t*   ranges,
    _Out_   FdtDmaMap_t*          result)
{
    struct __PlatformRam ram = { 0 };
    oserr_t              status;

    status = FdtWalkResources(tree, __PlatformCollectRam, &ram);
    if (status != OS_EOK) {
        ERROR("__PlatformDmaRam: node %u could not walk the tree for RAM (%u)", node, status);
        return status;
    }

    if (ram.Status != OS_EOK) {
        ERROR("__PlatformDmaRam: node %u found unusable RAM ranges (%u)", node, ram.Status);
        return ram.Status;
    }
    
    if (!ram.Map.Count) {
        ERROR("__PlatformDmaRam: node %u found no RAM ranges", node);
        return OS_ENOENT;
    }

    // Validate and sort the RAM ranges before stepping through bus windows.
    status = FdtDmaCompose(ranges, &ram.Map, result);
    if (status != OS_EOK) {
        ERROR("__PlatformDmaRam: node %u could not compose the RAM ranges (%u)", node, status);
        return status;
    }
    return OS_EOK;
}

// Applies the dma-ranges of every bus on the path to the RAM ranges, from the
// outermost bus under the root down to the device's own parent bus.
static oserr_t
__PlatformDmaApplyBuses(
    _In_    const struct FdtTree*      tree,
    _In_    uint32_t                   node,
    _In_    const struct FdtResources* pathNodes[FDT_MAX_DEPTH],
    _In_    uint32_t                   count,
    _InOut_ FdtDmaBusWindows_t*        ranges,
    _InOut_ FdtDmaMap_t*               result)
{
    const struct FdtResources* resource;
    oserr_t                    status;

    // pathNodes[count - 1] is the root (no parent), and pathNodes[0] is the
    // leaf device, so buses sit at indices count - 2 down to 1 (visited here
    // as pathNodes[i - 1]).
    for (uint32_t i = count - 1; i > 1; i--) {
        resource = pathNodes[i - 1];

        status = FdtDecodeDmaRanges(
            resource,
            FdtDmaAddressSimple,
            FdtDmaAddressSimple,
            ranges
        );
        if (status != OS_EOK) {
            ERROR("__PlatformDmaApplyBuses: node %u could not decode dma-ranges of parent %u (%u)",
                  node, resource->NodeOffset, status);
            return status;
        }

        // A bus without a dma-ranges property gives no DMA route. It is not
        // treated as 1:1: on BCM2711, for example, devices on /soc see RAM
        // at 0xc0000000, so guessing 1:1 would hand out wrong addresses.
        // Linux guesses 1:1 with a 32-bit mask for platform devices, but
        // only for compatibility with old trees. Here only a three-node
        // path (root -> bus -> device, so count == 3 and i == 2) can ask
        // for a board fallback route, which libfdt keeps per SoC.
        if (ranges->State == FdtDmaPropertyAbsent) {
            if (count != 3 || i != 2) {
                ERROR("__PlatformDmaApplyBuses: node %u has no DMA route through parent %u",
                      node, resource->NodeOffset);
                return OS_ENOTSUPPORTED;
            }

            status = FdtBoardDmaRanges(tree, node, ranges);
            if (status != OS_EOK) {
                ERROR("__PlatformDmaApplyBuses: node %u has no DMA route through parent %u (%u)",
                      node, resource->NodeOffset, status);
                return status;
            }
        }

        status = FdtDmaCompose(ranges, result, result);
        if (status != OS_EOK) {
            ERROR("__PlatformDmaApplyBuses: node %u could not apply dma-ranges of parent %u (%u)",
                  node, resource->NodeOffset, status);
            return status;
        }
    }
    return OS_EOK;
}

oserr_t
FdtPlatformDma(
    _In_  const struct FdtTree* tree,
    _In_  uint32_t              node,
    _Out_ FdtDmaMap_t*          map)
{
    const struct FdtResources* pathNodes[FDT_MAX_DEPTH];
    const struct FdtResources* resource = FdtTreeNode(tree, node);
    FdtDmaMap_t                result;
    uint32_t                   count = 0;
    oserr_t                    status;

    FdtDmaBusWindows_t ranges = {
        .State = FdtDmaPropertyIdentity,
        .ChildLimit = UINT64_MAX
    };

    if (resource == NULL) {
        ERROR("FdtPlatformDma: node %u does not exist", node);
        return OS_ENOENT;
    }

    // Check the whole path from the device to the root before any RAM
    // translation begins. Then start from the RAM ranges, and narrow them
    // through each bus from the root down to the device.
    status = __PlatformDmaPath(tree, node, resource, pathNodes, &count);
    if (status != OS_EOK) {
        return status;
    }

    status = __PlatformDmaRam(tree, node, &ranges, &result);
    if (status != OS_EOK) {
        return status;
    }

    status = __PlatformDmaApplyBuses(tree, node, pathNodes, count, &ranges, &result);
    if (status != OS_EOK) {
        return status;
    }

    *map = result;
    return OS_EOK;
}

oserr_t
FdtPlatformTranslatedDma(
    _In_  const struct FdtTree*  tree,
    _In_  uint32_t               node,
    _Out_ uint32_t*              phandleOut,
    _Out_ enum DmDmaCachePolicy* cachePolicyOut)
{
    const struct FdtResources* resource;
    const uint8_t*             iommus;
    uint32_t                   iommusLength = 0;
    uint32_t                   length;
    bool                       hasIommu;

    if (tree == NULL || phandleOut == NULL || cachePolicyOut == NULL) {
        return OS_EINVALPARAMS;
    }

    resource = FdtTreeNode(tree, node);
    if (resource == NULL) {
        ERROR("FdtPlatformTranslatedDma: node %u does not exist", node);
        return OS_ENOENT;
    }

    iommus = FdtProperty(&resource->View, "iommus", &iommusLength);
    hasIommu = iommus != NULL || FdtProperty(&resource->View, "iommu-map", &length) != NULL;
    if (!hasIommu) {
        return OS_ENOENT;
    }

    if (resource->Disabled || resource->ParentDisabled) {
        return OS_ENOENT;
    }

    if (resource->Malformed || resource->ParentMalformed) {
        ERROR("FdtPlatformTranslatedDma: node %u or parent is malformed", node);
        return OS_EINVALPARAMS;
    }

    if (iommus != NULL && (iommusLength < 4 || (iommusLength % 4) != 0)) {
        ERROR("FdtPlatformTranslatedDma: node %u has malformed iommus length %u", node, iommusLength);
        return OS_ENOTSUPPORTED;
    }

    if (__DmaNodeIsPci(resource) ||
        FdtProperty(&resource->View, "dma-parent", &length) != NULL ||
        FdtProperty(&resource->View, "memory-region", &length) != NULL) {
        ERROR("FdtPlatformTranslatedDma: node %u has unsupported translated properties", node);
        return OS_ENOTSUPPORTED;
    }

    if (resource->Phandle == 0 || resource->Phandle == UINT32_MAX) {
        ERROR("FdtPlatformTranslatedDma: node %u lacks a valid phandle for IOMMU routing", node);
        return OS_ENOTSUPPORTED;
    }

    *phandleOut = resource->Phandle;
    *cachePolicyOut = FdtProperty(&resource->View, "dma-coherent", &length) != NULL ?
                      DmDmaCacheCoherent : DmDmaCacheNonCoherent;
    return OS_EOK;
}

oserr_t
FdtPlatformIommuGroup(
    _In_  const struct FdtTree* tree,
    _In_  uint32_t              node,
    _Out_ uint32_t*             iommuPhandleOut)
{
    const struct FdtResources* resource;
    struct FdtResources        target;
    const uint8_t*             iommus;
    const uint8_t*             cells;
    uint32_t                   length;
    uint32_t                   targetPhandle;
    oserr_t                    status;

    if (tree == NULL || iommuPhandleOut == NULL) {
        return OS_EINVALPARAMS;
    }

    *iommuPhandleOut = 0;
    resource = FdtTreeNode(tree, node);
    if (resource == NULL) {
        return OS_ENOENT;
    }

    iommus = FdtProperty(&resource->View, "iommus", &length);
    if (iommus == NULL || length != 4) {
        return OS_ENOENT;
    }

    targetPhandle = FdtReadBe32(iommus);
    if (targetPhandle == 0 || targetPhandle == UINT32_MAX) {
        ERROR("FdtPlatformIommuGroup: node %u has invalid iommus phandle %u", node, targetPhandle);
        return OS_ENOTSUPPORTED;
    }

    status = FdtFindResources(tree, targetPhandle, &target);
    if (status == OS_ENOENT) {
        return OS_ENOENT;
    }
    if (status != OS_EOK) {
        ERROR("FdtPlatformIommuGroup: node %u target iommu %u lookup failed: %u",
              node, targetPhandle, status);
        return status;
    }

    cells = FdtProperty(&target.View, "#iommu-cells", &length);
    if (cells == NULL || length != 4 || FdtReadBe32(cells) != 0) {
        return OS_ENOENT;
    }

    if (target.Disabled || target.ParentDisabled || target.Malformed || target.ParentMalformed) {
        ERROR("FdtPlatformIommuGroup: node %u target iommu %u is disabled or malformed",
              node, targetPhandle);
        return OS_ENOTSUPPORTED;
    }

    *iommuPhandleOut = targetPhandle;
    return OS_EOK;
}

oserr_t
FdtPlatformAddGroupMember(
    _InOut_ DmDmaDescription_t* description,
    _In_    uuid_t              selfDevice,
    _In_    uuid_t              peerDevice,
    _In_    uint32_t            peerPhandle)
{
    uint32_t insertAt;

    if (description == NULL || peerDevice == UUID_INVALID || peerDevice == selfDevice ||
        peerPhandle == 0 || peerPhandle == UINT32_MAX ||
        peerPhandle == description->RequesterId) {
        return OS_EINVALPARAMS;
    }

    for (uint32_t i = 0; i < description->OtherMemberCount; i++) {
        if (description->OtherMembers[i].DeviceId == peerDevice ||
            description->OtherMembers[i].RequesterId == peerPhandle) {
            return OS_EINVALPARAMS;
        }
    }

    if (description->OtherMemberCount >= DM_DMA_MAX_OTHER_MEMBERS) {
        ERROR("FdtPlatformAddGroupMember: device %u exceeds %u other group members",
              selfDevice, DM_DMA_MAX_OTHER_MEMBERS);
        return OS_ENOTSUPPORTED;
    }

    // Keep OtherMembers sorted by ascending phandle so every member of the
    // group builds an identical request list regardless of discovery order.
    insertAt = description->OtherMemberCount;
    while (insertAt > 0 && description->OtherMembers[insertAt - 1].RequesterId > peerPhandle) {
        description->OtherMembers[insertAt] = description->OtherMembers[insertAt - 1];
        insertAt--;
    }

    description->OtherMembers[insertAt] = (DmDmaMember_t) {
        .DeviceId = peerDevice,
        .RequesterId = peerPhandle
    };
    description->OtherMemberCount++;
    return OS_EOK;
}
