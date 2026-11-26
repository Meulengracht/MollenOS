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
 */

//#define __TRACE
#include <firmware/bindings/pci.h>
#include <firmware/tree/tree.h>
#include <ddk/utils.h>
#include <stdlib.h>
#include <string.h>

struct __PciNode {
    int            HasDomain;
    uint32_t       Domain;
    const uint8_t* InterruptMap;
    uint32_t       InterruptMapLength;
    const uint8_t* InterruptMask;
    uint32_t       InterruptMaskLength;
};

struct __PciWalk {
    struct FdtTree* Tree;
    uint32_t*       ReservedDomains;
    size_t          ReservedCount;
    uint64_t        NextDomain;
    oserr_t         Status;
    FdtPciHostFn    Callback;
    void*           Context;
};

// Choose a domain number for a host whose firmware did not provide one. The
// full list is checked so this choice cannot take a number used by a later host.
static oserr_t
__PciNextDomain(
    _InOut_ struct __PciWalk* walk,
    _Out_   uint32_t*         domainOut)
{
    size_t index;

    // Firmware numbers are not required to be in order. After skipping a used
    // number, restart because the next candidate may also appear later in the list.
    // Numbers assigned by this function are already below NextDomain.
    index = 0;
    while (index < walk->ReservedCount) {
        if (walk->NextDomain == walk->ReservedDomains[index]) {
            walk->NextDomain++;
            index = 0;
        } else {
            index++;
        }
    }
    if (walk->NextDomain > UINT32_MAX) {
        ERROR("__PciNextDomain: no unused PCI domain remains");
        return OS_EOVERFLOW;
    }

    *domainOut = (uint32_t)walk->NextDomain++;
    return OS_EOK;
}

// Use the Device Tree's hardware names to select only controllers this code
// knows how to configure. An unknown host must not be treated as generic ECAM.
int
FdtPciHostType(
    _In_  const struct FdtNode* node,
    _Out_ enum FdtPciHostType*  type)
{
    if (g_fdtPciBoardHooks.HostType(node, type)) {
        return 1;
    }

    if (FdtCompatible(node, "pci-host-ecam-generic")) {
        *type = FdtPciHostEcam;
        return 1;
    }
    return 0;
}

static void
__ClassifyDmaWindows(
    _InOut_ struct FdtPciHost* host);

// Read either host-to-device ranges or device-to-memory ranges. Their firmware
// entries have the same layout. Only the source property, destination list, and
// direction of address translation differ. The node must have a parent, and
// windows must have room for 16 entries with windowCount initially zero.
static int
__PciReadWindows(
    _In_    const struct FdtResources* nodes,
    _In_    int                        depth,
    _In_    const struct FdtResources* node,
    _In_    int                        dma,
    _Out_   struct FdtPciWindow*       windows,
    _InOut_ uint32_t*                  windowCount)
{
    const uint8_t*       ranges;
    uint32_t             rangesLength;
    uint32_t             addressCells = nodes[depth - 1].AddressCells;
    uint32_t             cells;
    uint32_t             offset;
    struct FdtPciWindow* window;

    ranges = dma ? node->DmaRanges : node->Ranges;
    rangesLength = dma ? node->DmaRangesLength : node->RangesLength;
    if (rangesLength == 0) {
        return 1;
    }

    if (node->AddressCells != 3 || node->SizeCells == 0 || node->SizeCells > 2) {
        ERROR("__PciReadWindows: node %u has invalid %s cell counts",
            node->NodeOffset, dma ? "dma-ranges" : "ranges");
        return 0;
    }

    cells = 3 + addressCells + node->SizeCells;
    if (rangesLength % (cells * 4) != 0 || rangesLength / (cells * 4) > 16) {
        ERROR("__PciReadWindows: node %u has invalid %s length %u",
            node->NodeOffset, dma ? "dma-ranges" : "ranges", rangesLength);
        return 0;
    }

    for (offset = 0; offset < rangesLength; offset += cells * 4) {
        window = &windows[(*windowCount)++];
        window->Attributes = FdtReadBe32(ranges + offset);
        window->Space = FDT_PCI_SPACE_FROM_ATTRIBUTES(window->Attributes);
        window->BusBase = FdtReadCells(ranges + offset + 4, 2);
        window->PhysicalBase = FdtReadCells(ranges + offset + 12, addressCells);
        window->Length = FdtReadCells(
            ranges + offset + (3 + addressCells) * 4,
            node->SizeCells
        );
        
        if (window->Length == 0 || window->Length - 1 > UINT64_MAX - window->BusBase) {
            ERROR("__PciReadWindows: node %u %s window at byte %u has an invalid extent",
                node->NodeOffset, dma ? "dma-ranges" : "ranges", offset);
            return 0;
        }
        
        if (!FdtTranslateAddress(nodes, depth - 1, window->Length, &window->PhysicalBase, dma)) {
            ERROR("__PciReadWindows: node %u %s window at byte %u cannot be translated",
                node->NodeOffset, dma ? "dma-ranges" : "ranges", offset);
            return 0;
        }
    }
    return 1;
}

// Read the firmware bus-number limits and cap them to the configuration space
// this controller can actually expose. This keeps device scanning within the
// host's declared bus range and, for ECAM, within its mapped memory range.
static int
__PciReadBusRange(
    _In_  const struct FdtNode*    node,
    _In_  const struct FdtPciHost* host,
    _Out_ uint8_t*                 busStartOut,
    _Out_ uint8_t*                 busEndOut)
{
    const uint8_t* busRange;
    uint32_t       busRangeLength;
    uint32_t       busStart = 0;
    uint32_t       busEnd = 255;
    uint64_t       busesDecoded;

    busRange = FdtProperty(node, "bus-range", &busRangeLength);
    if (busRange != NULL && busRangeLength != 8) {
        ERROR("__PciReadBusRange: node %u has invalid bus-range length %u",
            node->NodeOffset, busRangeLength);
        return 0;
    }

    if (busRangeLength == 8) {
        busStart = FdtReadBe32(busRange);
        busEnd = FdtReadBe32(busRange + 4);
    }
    
    if (busStart > 255 || busEnd > 255 || busEnd < busStart) {
        ERROR("__PciReadBusRange: node %u has invalid bus-range %u-%u",
            node->NodeOffset, busStart, busEnd);
        return 0;
    }

    busesDecoded = host->Type == FdtPciHostEcam ? host->EcamLength >> 20 : 256;
    if (busesDecoded == 0) {
        ERROR("__PciReadBusRange: node %u configuration range cannot expose a bus", node->NodeOffset);
        return 0;
    }

    if ((uint64_t)(busEnd - busStart) + 1 > busesDecoded) {
        TRACE("__PciReadBusRange: node %u limiting bus range to configuration window", node->NodeOffset);
        busEnd = busStart + (uint32_t)busesDecoded - 1;
    }

    *busStartOut = (uint8_t)busStart;
    *busEndOut = (uint8_t)busEnd;
    return 1;
}

// Build a complete, checked host description before invoking the caller. If
// any required range cannot be decoded, skip this host rather than expose a
// partly initialized description that later code could mistake for usable.
static void
__EmitPciHost(
    _In_    const struct FdtResources* nodes,
    _In_    int                        depth,
    _In_    const struct FdtResources* node,
    _InOut_ struct __PciWalk*          walk)
{
    struct __PciNode  pci = { 0 };
    struct FdtPciHost host = { 0 };
    oserr_t           status;

    TRACE("__EmitPciHost(node=%u)", node->NodeOffset);
    // The register range identifies the host's control registers. Without a
    // trustworthy range, consumers cannot safely access or configure the host.
    if (node->Malformed || node->ParentMalformed || node->RegisterStatus != OS_EOK) {
        ERROR("__EmitPciHost: node %u has malformed or unsupported register layout (%u)",
            node->NodeOffset, node->RegisterStatus);
        return;
    }

    host.NodeOffset = node->NodeOffset;
    host.EcamBase   = node->PhysicalBase;
    host.EcamLength = node->PhysicalLength;
    // __PciVisit already selected this node's supported host type.
    FdtPciHostType(&node->View, &host.Type);
    
    // Generic ECAM is the only kind this file knows by itself. Every other
    // kind was matched by a board file, which also reads its settings.
    if (host.Type != FdtPciHostEcam) {
        status = g_fdtPciBoardHooks.HostSettings(&node->View, &host);
        if (status != OS_EOK) {
            ERROR("__EmitPciHost: node %u host settings rejected (%u)", node->NodeOffset, status);
            return;
        }
    }
    pci.InterruptMap = FdtProperty(&node->View, "interrupt-map", &pci.InterruptMapLength);
    pci.InterruptMask = FdtProperty(&node->View, "interrupt-map-mask", &pci.InterruptMaskLength);
    
    status = FdtScalar(&node->View, "linux,pci-domain", &pci.Domain);
    if (status != OS_EOK && status != OS_ENOENT) {
        ERROR("__EmitPciHost: node %u PCI domain rejected (%u)", node->NodeOffset, status);
        return;
    }

    pci.HasDomain = status == OS_EOK;
    host.Phandle = node->Phandle;
    host.MsiParent = node->MsiParent;
    host.MsiParentLength = node->MsiParentLength;
    host.InterruptParent = node->InterruptParent;
    host.Interrupts = node->Interrupts;
    host.InterruptsLength = node->InterruptsLength;
    host.InterruptsExtended = node->InterruptsExtended;
    host.InterruptsExtendedLength = node->InterruptsExtendedLength;
    host.InterruptNames = node->InterruptNames;
    host.InterruptNamesLength = node->InterruptNamesLength;
    host.Tree = walk->Tree;
    host.InterruptMap = pci.InterruptMap;
    host.InterruptMapLength = pci.InterruptMapLength;
    host.InterruptMask = pci.InterruptMask;
    host.InterruptMaskLength = pci.InterruptMaskLength;
    host.Resets = node->Resets;
    host.ResetsLength = node->ResetsLength;
    host.ResetNames = node->ResetNames;
    host.ResetNamesLength = node->ResetNamesLength;
    host.Clocks = node->Clocks;
    host.ClocksLength = node->ClocksLength;
    host.ClockNames = node->ClockNames;
    host.ClockNamesLength = node->ClockNamesLength;
    
    // "ranges" maps processor accesses to PCI resources.
    if (!__PciReadWindows(nodes, depth, node, 0, host.Windows, &host.WindowCount)) {
        ERROR("__EmitPciHost: node %u outbound windows rejected", node->NodeOffset);
        return;
    }

    // "dma-ranges" maps device memory requests to system addresses.
    if (!__PciReadWindows(nodes, depth, node, 1, host.DmaWindows, &host.DmaWindowCount)) {
        ERROR("__EmitPciHost: node %u DMA windows rejected", node->NodeOffset);
        return;
    }

    if (!__PciReadBusRange(&node->View, &host, &host.BusStart, &host.BusEnd)) {
        ERROR("__EmitPciHost: node %u bus range rejected", node->NodeOffset);
        return;
    }

    // Preserve firmware's identity when supplied. Otherwise assign a number
    // that was not reserved during the first tree walk.
    if (pci.HasDomain) {
        host.Segment = pci.Domain;
    } else {
        walk->Status = __PciNextDomain(walk, &host.Segment);
        if (walk->Status != OS_EOK) {
            ERROR("__EmitPciHost: node %u domain assignment failed (%u)", node->NodeOffset, walk->Status);
            return;
        }
    }

    __ClassifyDmaWindows(&host);
    TRACE("__EmitPciHost: domain %u buses %u-%u, %u outbound and %u DMA windows",
        host.Segment, host.BusStart, host.BusEnd, host.WindowCount, host.DmaWindowCount);
    // The host description lasts only for this call. Property pointers in a
    // copied description remain valid only while the tree is alive.
    walk->Callback(&host, walk->Context);
}

// Mark an unknown memory window as RAM when it contains a memory node's range
// or lies within that range. This classifies the destination, but does not prove
// that every address in a larger window is backed by installed memory.
static void
__ClassifyMemory(
    _In_    const struct FdtResources* nodes,
    _In_    int                        depth,
    _InOut_ void*                      context)
{
    struct FdtPciHost*         host = context;
    const struct FdtResources* node = &nodes[depth];
    uint32_t                   ac;
    uint32_t                   sc;
    uint32_t                   stride;
    uint64_t                   base;
    uint64_t                   length;
    struct FdtPciWindow*       window;
    uint32_t                   offset;
    uint32_t                   i;

    if (depth == 0 || !node->IsMemory) {
        return;
    }
    
    if (node->Disabled || node->ParentDisabled) {
        return;
    }

    if (node->Malformed || node->ParentMalformed) {
        WARNING("__ClassifyMemory: node %u or its parent has malformed resources",
            node->NodeOffset);
        return;
    }

    // A memory node's "reg" entries use the parent bus's address and size cell
    // counts. Validate that layout before reading the entries as byte ranges.
    ac = nodes[depth - 1].AddressCells;
    sc = nodes[depth - 1].SizeCells;
    stride = (ac + sc) * 4;
    if (!ac || ac > 2 || !sc || sc > 2 || node->RegLength % stride) {
        WARNING("__ClassifyMemory: node %u has an unsupported memory register layout", node->NodeOffset);
        return;
    }

    for (offset = 0; offset < node->RegLength; offset += stride) {
        base = FdtReadCells(node->Reg + offset, ac);
        length = FdtReadCells(node->Reg + offset + ac * 4, sc);
        if (!FdtTranslateAddress(nodes, depth - 1, length, &base, 0)) {
            WARNING("__ClassifyMemory: node %u memory range at byte %u cannot be translated",
                node->NodeOffset, offset);
            continue;
        }
        
        for (i = 0; i < host->DmaWindowCount; i++) {
            window = &host->DmaWindows[i];
            if (window->Kind != FdtDmaWindowUnknown) {
                continue;
            }

            if (window->Space != FdtPciSpaceMemory32 && window->Space != FdtPciSpaceMemory64) {
                continue;
            }

            if (FdtContainsRange(window->PhysicalBase, window->Length, base, length) ||
                FdtContainsRange(base, length, window->PhysicalBase, window->Length)) {
                window->Kind = FdtDmaWindowRam;
            }
        }
    }
}

oserr_t
FdtPciReadLink(
    _In_    const struct FdtNode* node,
    _InOut_ struct FdtPciLink*    link)
{
    const uint8_t* value;
    uint32_t       length;
    oserr_t        status;

    // Firmware may omit these settings, so absence is different from an error.
    status = FdtScalar(node, "max-link-speed", &link->MaxSpeed);
    if (status != OS_EOK && status != OS_ENOENT) {
        ERROR("FdtPciReadLink: malformed max-link-speed (%u)", status);
        return OS_EINVALPARAMS;
    }

    if (status == OS_EOK && (!link->MaxSpeed || link->MaxSpeed > 6)) {
        ERROR("FdtPciReadLink: invalid max-link-speed %u", link->MaxSpeed);
        return OS_EINVALPARAMS;
    }

    status = FdtScalar(node, "num-lanes", &link->Lanes);
    if (status != OS_EOK && status != OS_ENOENT) {
        ERROR("FdtPciReadLink: malformed num-lanes (%u)", status);
        return OS_EINVALPARAMS;
    }

    if (status == OS_EOK && (!link->Lanes || link->Lanes > 16)) {
        ERROR("FdtPciReadLink: invalid num-lanes %u", link->Lanes);
        return OS_EINVALPARAMS;
    }

    // A power-of-two lane count is required by the PCIe link setup.
    if (status == OS_EOK && (link->Lanes & (link->Lanes - 1))) {
        ERROR("FdtPciReadLink: num-lanes %u is not a power of two", link->Lanes);
        return OS_EINVALPARAMS;
    }

    value = FdtProperty(node, "aspm-no-l0s", &length);
    if (value && length) {
        ERROR("FdtPciReadLink: aspm-no-l0s must be a boolean property");
        return OS_EINVALPARAMS;
    }
    link->NoL0s = value != NULL;
    return OS_EOK;
}

oserr_t
FdtResolvePciMsi(
    _In_  const struct FdtPciHost* host,
    _Out_ struct FdtPciMsi*        msi)
{
    struct FdtResources controller;
    struct FdtPciHost   source;
    enum FdtPciHostType type;
    uint32_t            controllerHandle;
    struct FdtPciMsi    result = { 0 };
    oserr_t             status;

    TRACE("FdtResolvePciMsi(host=%p)", host);

    // An MSI is a device memory write that triggers an interrupt. Resolve the
    // controller and interrupt route before updating the caller's output.
    if (host == NULL || msi == NULL) {
        WARNING("FdtResolvePciMsi missing host or output");
        return OS_EINVALPARAMS;
    }

    if (host->MsiParent == NULL) {
        TRACE("FdtResolvePciMsi no msi-parent");
        return OS_ENOENT;
    }

    if (host->MsiParentLength != 4) {
        ERROR("FdtResolvePciMsi msi-parent must contain one phandle");
        return OS_EINVALPARAMS;
    }

    // The four-byte value names the firmware entry that provides MSI routing.
    controllerHandle = FdtReadBe32(host->MsiParent);
    if (controllerHandle == 0) {
        ERROR("FdtResolvePciMsi msi-parent phandle is zero");
        return OS_EINVALPARAMS;
    }

    status = FdtFindResources(host->Tree, controllerHandle, &controller);
    if (status != OS_EOK) {
        ERROR("FdtResolvePciMsi controller %u lookup failed: %u", controllerHandle, status);
        return status;
    }

    // The controller must use a phandle alone, with no extra MSI argument cells.
    if (!controller.IsMsiController || controller.MsiCells != 0) {
        WARNING("FdtResolvePciMsi controller %u is not a zero-cell MSI controller", controllerHandle);
        return OS_ENOTSUPPORTED;
    }

    // A board file may know the controller as a block of its own. Any other
    // controller must be a PCI host that delivers the MSIs itself.
    result.IsMip = g_fdtPciBoardHooks.IsMsiController(&controller.View);
    if (!result.IsMip && !FdtPciHostType(&controller.View, &type)) {
        WARNING("FdtResolvePciMsi controller %u has an unsupported controller type", controllerHandle);
        return OS_ENOTSUPPORTED;
    }

    if (controller.RegisterStatus != OS_EOK) {
        ERROR("FdtResolvePciMsi controller %u has invalid registers: %u",
            controllerHandle, controller.RegisterStatus);
        return controller.RegisterStatus;
    }

    result.Controller = controller.Phandle;
    result.RegisterBase = controller.PhysicalBase;
    result.RegisterLength = controller.PhysicalLength;

    if (result.IsMip) {
        status = g_fdtPciBoardHooks.MsiController(host->Tree, &controller, &result);
        if (status != OS_EOK) {
            ERROR("FdtResolvePciMsi controller %u description rejected: %u", controllerHandle, status);
            return status;
        }
    } else {
        // This controller stores the shared "msi" interrupt route. Use a copy
        // of the PCI host description with the controller's interrupt fields.
        source = *host;
        source.InterruptParent = controller.InterruptParent;
        source.Interrupts = controller.Interrupts;
        source.InterruptsLength = controller.InterruptsLength;
        source.InterruptsExtended = controller.InterruptsExtended;
        source.InterruptsExtendedLength = controller.InterruptsExtendedLength;
        source.InterruptNames = controller.InterruptNames;
        source.InterruptNamesLength = controller.InterruptNamesLength;

        status = FdtResolvePciNamedInterrupt(&source, "msi", &result.Interrupt);
        if (status != OS_EOK) {
            WARNING("FdtResolvePciMsi named MSI interrupt lookup failed: %u", status);
            return status;
        }
    }

    *msi = result;
    return OS_EOK;
}

// Mark known MSI and peer-device destinations first, then compare remaining
// ranges with actual memory nodes. This order avoids labeling an interrupt or
// another device's address space as ordinary RAM.
static void
__ClassifyDmaWindows(
    _InOut_ struct FdtPciHost* host)
{
    struct FdtPciMsi     msi;
    struct FdtPciWindow* window;
    int                  hasMip = 0;
    oserr_t              status;

    status = FdtResolvePciMsi(host, &msi);
    if (status != OS_EOK) {
        // MSI metadata is optional. Continue classifying peer and RAM windows
        // without it.
        if (status != OS_ENOENT) {
            WARNING("__ClassifyDmaWindows: domain %u MSI classification unavailable (%u)",
                host->Segment, status);
        }
    } else {
        hasMip = msi.IsMip;
    }

    for (uint32_t i = 0; i < host->DmaWindowCount; i++) {
        window = &host->DmaWindows[i];
        
        // MIP interrupts are raised by writes to their doorbell address. Check
        // both bus and translated physical addresses to avoid matching an
        // unrelated range that happens to contain the same bus address.
        if (hasMip && FdtContainsRange(window->BusBase, window->Length,
                msi.DoorbellBase, msi.DoorbellLength) &&
            msi.RegisterBase >= window->PhysicalBase &&
            msi.RegisterBase - window->PhysicalBase == msi.DoorbellBase - window->BusBase) {
            window->Kind = FdtDmaWindowMsi;
            continue;
        }
        
        // A DMA destination inside a processor-to-PCI window points at another
        // PCI resource, rather than at system RAM.
        for (uint32_t j = 0; j < host->WindowCount; j++) {
            if (FdtContainsRange(host->Windows[j].PhysicalBase, host->Windows[j].Length,
                    window->PhysicalBase, window->Length)) {
                window->Kind = FdtDmaWindowPeer;
                break;
            }
        }
    }
    
    // A device's DMA range may include addresses that are not backed by RAM.
    // Compare it with the firmware's descriptions of installed memory instead
    // of guessing from the range's order or from an address that starts at zero.
    status = FdtWalkResources(host->Tree, __ClassifyMemory, host);
    if (status != OS_EOK) {
        // Continue enumeration with the classifications collected so far.
        WARNING("__ClassifyDmaWindows: domain %u memory classification incomplete (%u)",
            host->Segment, status);
    }
}

// Convert only when one firmware window contains the entire request. Returning
// the first address for a partly covered range would make later accesses cross
// into an unmapped or differently translated region.
oserr_t
FdtTranslatePciAddress(
    _In_  const struct FdtPciHost* host,
    _In_  FdtPciSpace_t            space,
    _In_  uint64_t                 address,
    _In_  uint64_t                 length,
    _Out_ uint64_t*                physicalOut)
{
    const struct FdtPciWindow* window;
    uint64_t                   busOffset;

    TRACE("FdtTranslatePciAddress(host=%p, space=%u, address=0x%llx, length=0x%llx)",
        host, space, (unsigned long long)address, (unsigned long long)length);
    
    if (host == NULL || physicalOut == NULL) {
        ERROR("FdtTranslatePciAddress: missing host or output");
        return OS_EINVALPARAMS;
    }

    if (host->WindowCount > 16 || length == 0 || length - 1 > UINT64_MAX - address) {
        ERROR("FdtTranslatePciAddress: domain %u has invalid windows or request extent", host->Segment);
        return OS_EINVALPARAMS;
    }

    for (uint32_t index = 0; index < host->WindowCount; index++) {
        window = &host->Windows[index];
        // PCI memory addresses of the 32-bit and 64-bit kinds share compatible
        // windows. I/O addresses must still match their own kind exactly.
        if ((window->Space != space &&
               !((space == FdtPciSpaceMemory32 || space == FdtPciSpaceMemory64) &&
                (window->Space == FdtPciSpaceMemory32 || window->Space == FdtPciSpaceMemory64)))) {
            continue;
        }

        if (!FdtContainsRange(window->BusBase, window->Length, address, length)) {
            continue;
        }

        busOffset = address - window->BusBase;
        if (busOffset > UINT64_MAX - window->PhysicalBase ||
            length - 1 > UINT64_MAX - window->PhysicalBase - busOffset) {
            ERROR("FdtTranslatePciAddress: domain %u window %u physical extent overflows",
                host->Segment, index);
            return OS_EINVALPARAMS;
        }

        *physicalOut = window->PhysicalBase + busOffset;
        return OS_EOK;
    }
    WARNING("FdtTranslatePciAddress: domain %u has no window covering the requested range", host->Segment);
    return OS_ENOENT;
}

// Parse one interrupt-map entry. The controller named by the entry determines
// how many address and interrupt cells follow it, so it also determines where
// the next entry starts. A well-formed nonmatching entry is not an error.
static oserr_t
__PciDecodeInterruptMapEntry(
    _In_  const struct FdtPciHost* host,
    _In_  const uint8_t*           entry,
    _In_  uint32_t                 available,
    _In_  const uint32_t*          key,
    _Out_ uint32_t*                strideOut,
    _Out_ int*                     matchesOut,
    _Out_ struct FdtInterrupt*     interruptOut)
{
    struct FdtResources controller = { 0 };
    uint32_t            stride;
    uint32_t            index;
    uint32_t            mask;
    const uint8_t*      specifier;
    int                 matches = 1;
    oserr_t             status;

    memset(interruptOut, 0, sizeof(*interruptOut));
    if (available < 20) {
        ERROR("__PciDecodeInterruptMapEntry: domain %u has a truncated entry", host->Segment);
        return OS_EINVALPARAMS;
    }

    status = FdtFindResources(
        host->Tree,
        FdtReadBe32(entry + 16),
        &controller
    );
    if (status != OS_EOK) {
        WARNING("__PciDecodeInterruptMapEntry: domain %u controller lookup failed (%u)", host->Segment, status);
        return status;
    }

    if (!controller.HasAddressCells) {
        controller.AddressCells = 0;
    }
    
    if (controller.AddressCells > 2 || controller.InterruptCells == 0 ||
        controller.InterruptCells > 16) {
        WARNING("__PciDecodeInterruptMapEntry: controller %u cell counts unsupported", controller.Phandle);
        return OS_ENOTSUPPORTED;
    }

    stride = (5 + controller.AddressCells + controller.InterruptCells) * 4;
    if (stride > available) {
        ERROR("__PciDecodeInterruptMapEntry: controller %u specifier is truncated", controller.Phandle);
        return OS_EINVALPARAMS;
    }

    for (index = 0; index < 4; index++) {
        mask = host->InterruptMask == NULL ? UINT32_MAX :
                FdtReadBe32(host->InterruptMask + index * 4);
        if ((key[index] & mask) != (FdtReadBe32(entry + index * 4) & mask)) {
            matches = 0;
        }
    }
    if (matches) {
        specifier = entry + (5 + controller.AddressCells) * 4;
        status = FdtGicInterrupt(&controller, specifier, interruptOut);
        if (status != OS_EOK) {
            WARNING("__PciDecodeInterruptMapEntry: controller %u interrupt rejected (%u)",
                controller.Phandle, status);
            return status;
        }
    }

    *strideOut = stride;
    *matchesOut = matches;
    return OS_EOK;
}

// Resolve the older pin-based PCI interrupt path. Each interrupt-map entry can
// have a different controller format, so its referenced controller determines
// how many cells must be read before the next entry begins.
oserr_t
FdtResolvePciInterrupt(
    _In_  const struct FdtPciHost* host,
    _In_  unsigned int             bus,
    _In_  unsigned int             slot,
    _In_  unsigned int             function,
    _In_  unsigned int             pin,
    _Out_ int*                     lineOut,
    _Out_ unsigned int*            flagsOut)
{
    struct FdtInterrupt interrupt;
    uint32_t            key[4];
    uint32_t            offset = 0;
    uint32_t            stride;
    int                 matches;
    oserr_t             status;

    TRACE("FdtResolvePciInterrupt(host=%p, device=%u:%u.%u, pin=%u)", host, bus, slot, function, pin);
    if (host == NULL || lineOut == NULL || flagsOut == NULL) {
        ERROR("FdtResolvePciInterrupt: missing host or output");
        return OS_EINVALPARAMS;
    }
    if (bus > 255 || slot > 31 || function > 7 || pin == 0 || pin > 4) {
        ERROR("FdtResolvePciInterrupt: invalid device %u:%u.%u or pin %u", bus, slot, function, pin);
        return OS_EINVALPARAMS;
    }
    if (host->InterruptMap == NULL) {
        TRACE("FdtResolvePciInterrupt: domain %u has no interrupt-map", host->Segment);
        return OS_ENOENT;
    }
    if ((host->InterruptMapLength & 3) ||
        (host->InterruptMask != NULL && host->InterruptMaskLength != 16)) {
        ERROR("FdtResolvePciInterrupt: domain %u has malformed interrupt-map or mask", host->Segment);
        return OS_EINVALPARAMS;
    }

    // PCI identifies a device by bus, slot, and function. The fourth key value
    // is its interrupt pin. The firmware mask selects which bits are compared.
    key[0] = (bus << 16) | (slot << 11) | (function << 8);
    key[1] = 0;
    key[2] = 0;
    key[3] = pin;

    while (offset < host->InterruptMapLength) {
        status = __PciDecodeInterruptMapEntry(
            host,
            host->InterruptMap + offset,
            host->InterruptMapLength - offset,
            key,
            &stride,
            &matches,
            &interrupt
        );
        if (status != OS_EOK) {
            WARNING("FdtResolvePciInterrupt: domain %u entry at byte %u rejected (%u)",
                host->Segment, offset, status);
            return status;
        }

        if (matches) {
            *lineOut = interrupt.Line;
            *flagsOut = interrupt.Flags;
            TRACE("FdtResolvePciInterrupt: domain %u device %u:%u.%u pin %u maps to line %i",
                host->Segment, bus, slot, function, pin, interrupt.Line);
            return OS_EOK;
        }
        offset += stride;
    }
    WARNING("FdtResolvePciInterrupt: domain %u has no interrupt-map entry for device %u:%u.%u pin %u",
        host->Segment, bus, slot, function, pin);
    return OS_ENOENT;
}

// Resolve an interrupt by its parallel name list. Extended entries identify
// their own controller. Ordinary entries share the host's interrupt parent.
oserr_t
FdtResolvePciNamedInterrupt(
    _In_  const struct FdtPciHost* host,
    _In_  const char*              name,
    _Out_ struct FdtInterrupt*     interrupt)
{
    struct FdtResources controller;
    struct FdtInterrupt result = { 0 };
    const uint8_t*      cells;
    uint32_t            length;
    uint32_t            selected;
    uint32_t            names;
    uint32_t            index = 0;
    uint32_t            offset = 0;
    uint32_t            phandle;
    const uint8_t*      arguments;
    oserr_t             status;

    TRACE("FdtResolvePciNamedInterrupt(host=%p, name=%s)", host, name != NULL ? name : "(null)");
    if (host == NULL || name == NULL || interrupt == NULL) {
        ERROR("FdtResolvePciNamedInterrupt: missing host, name or output");
        return OS_EINVALPARAMS;
    }

    // Find both the requested position and the number of names so the parsed
    // interrupt list can later be checked for a matching number of entries.
    status = FdtNameIndex(host->InterruptNames, host->InterruptNamesLength, name, &selected, &names);
    if (status != OS_EOK) {
        if (status != OS_ENOENT) {
            ERROR("FdtResolvePciNamedInterrupt: domain %u name %s lookup failed (%u)",
                host->Segment, name, status);
        } else {
            TRACE("FdtResolvePciNamedInterrupt: domain %u has no interrupt named %s",
                host->Segment, name);
        }
        return status;
    }

    // The extended form carries a controller reference with each interrupt.
    // the regular form uses one shared parent from the host node.
    cells = host->InterruptsExtended != NULL ? host->InterruptsExtended : host->Interrupts;
    length = host->InterruptsExtended != NULL ? host->InterruptsExtendedLength : host->InterruptsLength;
    if (cells == NULL || (length & 3)) {
        ERROR("FdtResolvePciNamedInterrupt: domain %u name %s has malformed interrupt data",
            host->Segment, name);
        return OS_EINVALPARAMS;
    }

    while (offset < length) {
        phandle = host->InterruptsExtended != NULL ? 0 : host->InterruptParent;
        if (host->InterruptsExtended == NULL && !phandle) {
            ERROR("FdtResolvePciNamedInterrupt: domain %u has no interrupt parent", host->Segment);
            return OS_EINVALPARAMS;
        }

        status = FdtNextReference(
            host->Tree,
            cells,
            length,
            "#interrupt-cells",
            phandle,
            &offset,
            &controller,
            &arguments
        );
        if (status != OS_EOK) {
            WARNING("FdtResolvePciNamedInterrupt: domain %u name %s controller rejected (%u)",
                host->Segment, name, status);
            return status;
        }
        if (!controller.InterruptCells) {
            ERROR("FdtResolvePciNamedInterrupt: controller %u declares no interrupt cells", controller.Phandle);
            return OS_EINVALPARAMS;
        }

        // Decode only the requested entry, but continue parsing all entries so
        // malformed data or a mismatch with the name list is still detected.
        if (index == selected) {
            status = FdtGicInterrupt(&controller, arguments, &result);
            if (status != OS_EOK) {
                WARNING("FdtResolvePciNamedInterrupt: domain %u name %s interrupt rejected (%u)",
                    host->Segment, name, status);
                return status;
            }
        }
        index++;
    }

    if (index != names) {
        ERROR("FdtResolvePciNamedInterrupt: domain %u has %u interrupts but %u names",
            host->Segment, index, names);
        return OS_EINVALPARAMS;
    }

    *interrupt = result;
    return OS_EOK;
}

// First pass: reserve every explicit firmware number, including numbers on
// hosts that later cannot be emitted. This prevents an automatic choice from
// changing the identity firmware assigned to another group of buses.
static void
__PciReserveDomain(
    _In_    const struct FdtResources* nodes,
    _In_    int                        depth,
    _InOut_ void*                      context)
{
    struct __PciWalk*          walk = context;
    const struct FdtResources* node = &nodes[depth];
    enum FdtPciHostType        type;
    uint32_t                   domain;
    uint32_t*                  domains;
    oserr_t                    status;

    if (walk->Status != OS_EOK || depth == 0) {
        return;
    }
    if (node->Disabled || node->ParentDisabled) {
        return;
    }

    if (!FdtPciHostType(&node->View, &type)) {
        return;
    }
    status = FdtScalar(&node->View, "linux,pci-domain", &domain);
    if (status != OS_EOK) {
        if (status != OS_ENOENT) {
            ERROR("__PciReserveDomain: node %u has an invalid PCI domain (%u)", node->NodeOffset, status);
        }
        return;
    }

    // Keep this number unavailable even if the host later proves unusable.
    // Reusing it would make the number identify a different group of buses.
    domains = realloc(walk->ReservedDomains, (walk->ReservedCount + 1) * sizeof(uint32_t));
    if (domains == NULL) {
        ERROR("__PciReserveDomain: node %u domain reservation allocation failed", node->NodeOffset);
        walk->Status = OS_EOOM;
        return;
    }

    walk->ReservedDomains = domains;
    domains[walk->ReservedCount++] = domain;
}

// Second pass: emit only enabled nodes recognized as supported PCI hosts. This
// runs after domain reservation so automatic numbers cannot use explicit ones.
static void
__PciVisit(
    _In_    const struct FdtResources* nodes,
    _In_    int                        depth,
    _InOut_ void*                      context)
{
    struct __PciWalk*          walk = context;
    const struct FdtResources* node = &nodes[depth];
    enum FdtPciHostType        type;

    if (walk->Status != OS_EOK) {
        return;
    }

    if (depth == 0 || node->Disabled || node->ParentDisabled) {
        return;
    }
    if (!FdtPciHostType(&node->View, &type)) {
        return;
    }

    __EmitPciHost(nodes, depth, node, walk);
}

// Reserve firmware-selected domain numbers before reporting usable hosts.
// Automatic numbers are assigned in traversal order, skipping all explicit
// numbers even when their hosts appear later in the tree.
oserr_t
FdtEnumeratePciHosts(
    _In_    struct FdtTree* tree,
    _In_    FdtPciHostFn    callback,
    _InOut_ void*           context)
{
    oserr_t          status;
    struct __PciWalk walk = {
        .Tree = tree,
        .Callback = callback,
        .Context = context
    };

    TRACE("FdtEnumeratePciHosts(tree=%p)", tree);
    if (callback == NULL) {
        ERROR("FdtEnumeratePciHosts: missing callback");
        return OS_EINVALPARAMS;
    }
    
    status = FdtWalkResources(tree, __PciReserveDomain, &walk);
    if (status != OS_EOK) {
        ERROR("FdtEnumeratePciHosts: domain reservation traversal failed (%u)", status);
        goto cleanup;
    }
    if (walk.Status != OS_EOK) {
        status = walk.Status;
        ERROR("FdtEnumeratePciHosts: domain reservation failed (%u)", status);
        goto cleanup;
    }

    status = FdtWalkResources(tree, __PciVisit, &walk);
    if (status != OS_EOK) {
        ERROR("FdtEnumeratePciHosts: host traversal failed (%u)", status);
        goto cleanup;
    }
    status = walk.Status;
    if (status != OS_EOK) {
        ERROR("FdtEnumeratePciHosts: host enumeration failed (%u)", status);
    }

cleanup:
    free(walk.ReservedDomains);
    return status;
}
