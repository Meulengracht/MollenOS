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
#include <firmware/boards/rp1.h>
#include <firmware/bindings/dma.h>
#include <firmware/bindings/interrupt.h>
#include <firmware/tree/tree.h>
#include <ddk/utils.h>
#include <string.h>

typedef oserr_t (*__Rp1VisitFn)(
    _In_    const struct FdtResources* nodes,
    _In_    int                        depth,
    _In_    int                        busDepth,
    _InOut_ void*                      context);

struct __Rp1Walk {
    const struct FdtPciHost* Host;
    __Rp1VisitFn             Visit;
    void*                    Context;
    oserr_t                  Status;
    unsigned int             Buses;
};

struct __Rp1Children {
    const struct FdtPciHost*  Host;
    const struct FdtRp1Range* Ranges;
    uint32_t                  RangeCount;
    FdtRp1DeviceFn            Callback;
    void*                     Context;
    uint32_t                  Controller;
};

struct __Rp1DmaWalk {
    uint32_t           ChildNode;
    int                Found;
    const FdtDmaMap_t* Parent;
    FdtDmaMap_t        Result;
};

static int
__IsRp1Node(
    _In_ const struct FdtResources* node)
{
    // Firmware may name the controller type as "raspberrypi,rp1", or use an
    // "rp1" node with type "simple-bus", which groups devices under one bus.
    // Accept both descriptions used by different firmware versions.
    return FdtStringListContains(node->Compatible, node->CompatibleLength, "raspberrypi,rp1") ||
        (!strcmp(node->Name, "rp1") &&
         FdtStringListContains(node->Compatible, node->CompatibleLength, "simple-bus"));
}

static void
__VisitRp1(
    _In_    const struct FdtResources* nodes,
    _In_    int                        depth,
    _InOut_ void*                      context)
{
    struct __Rp1Walk*          walk = context;
    const struct FdtResources* node = &nodes[depth];
    const struct FdtResources* rp1;
    const struct FdtResources* host;
    enum FdtPciHostType        type;
    int                        isBus = __IsRp1Node(node);
    int                        busDepth = isBus ? depth : depth - 1;

    if (walk->Status != OS_EOK) {
        return;
    }

    if (busDepth < 1) {
        return;
    }
    if (node->Disabled || node->ParentDisabled) {
        TRACE("__VisitRp1: node %u is disabled or has a disabled parent", node->NodeOffset);
        return;
    }

    // Match the exact host and only the RP1 bus or its direct children. Other
    // hosts, disabled subtrees and nested peripherals do not belong to this walk.
    rp1 = &nodes[busDepth];
    host = &nodes[busDepth - 1];
    if (!__IsRp1Node(rp1) || host->NodeOffset != walk->Host->NodeOffset) {
        return;
    }
    
    if (!FdtPciHostType(&host->View, &type)) {
        WARNING("__VisitRp1: node %u host %u has an unsupported type",
            rp1->NodeOffset, host->NodeOffset);
        walk->Status = OS_ENOTSUPPORTED;
        return;
    }
    
    if (type != walk->Host->Type) {
        WARNING("__VisitRp1: node %u host %u type %u does not match selected type %u",
            rp1->NodeOffset, host->NodeOffset, type, walk->Host->Type);
        walk->Status = OS_ENOTSUPPORTED;
        return;
    }
    
    if (rp1->Malformed || rp1->ParentMalformed) {
        ERROR("__VisitRp1: node %u has malformed parent nodes", rp1->NodeOffset);
        walk->Status = OS_EINVALPARAMS;
        return;
    }

    // Validate the enclosing bus before consuming each child description.
    walk->Status = walk->Visit(nodes, depth, busDepth, walk->Context);
    if (walk->Status != OS_EOK) {
        WARNING("__VisitRp1: node %u rejected (%u)", node->NodeOffset, walk->Status);
        return;
    }
    if (isBus) {
        walk->Buses++;
    }
}

static oserr_t
__WalkRp1(
    _In_    const struct FdtPciHost* host,
    _In_    __Rp1VisitFn             visit,
    _InOut_ void*                    context)
{
    oserr_t          status;
    struct __Rp1Walk walk = {
        .Host = host,
        .Visit = visit,
        .Context = context,
        .Status = OS_EOK
    };

    status = FdtVisitSubtree(host->Tree, host->NodeOffset, __VisitRp1, &walk);
    if (status != OS_EOK) {
        ERROR("__WalkRp1: domain %u resource traversal failed (%u)", host->Segment, status);
        return status;
    }
    
    if (walk.Status != OS_EOK) {
        WARNING("__WalkRp1: domain %u RP1 traversal rejected (%u)", host->Segment, walk.Status);
        return walk.Status;
    }

    // More than one bus makes the firmware association ambiguous, even if the
    // requested child was found before the second bus in the tree.
    if (walk.Buses != 1) {
        if (walk.Buses != 0) {
            ERROR("__WalkRp1: domain %u has %u matching RP1 buses", host->Segment, walk.Buses);
            return OS_EINVALPARAMS;
        }
        TRACE("__WalkRp1: domain %u has no RP1 bus", host->Segment);
        return OS_ENOENT;
    }
    return OS_EOK;
}

// Tells whether assigned RP1 memory covers a whole CPU address range. Several
// assigned ranges may cover it together, one right after the other.
static int
__Rp1IsAssigned(
    _In_ const struct __Rp1Children* walk,
    _In_ uint64_t                    base,
    _In_ uint64_t                    length)
{
    uint64_t address = base;
    uint64_t last = base + (length - 1);
    uint32_t i = 0;

    // address is the first byte that is not known to be assigned yet.
    while (i < walk->RangeCount) {
        const struct FdtRp1Range* range = &walk->Ranges[i];

        if (!FdtContainsRange(range->Base, range->Length, address, 1)) {
            i++;
            continue;
        }
        if (last - address <= range->Length - 1 - (address - range->Base)) {
            return 1;
        }

        // Look for the range that goes on where this one ends.
        address = range->Base + range->Length;
        i = 0;
    }
    return 0;
}

// Checks the "ranges" property of the RP1 bus, which translates the
// registers of every child. Each entry has two 32-bit words for the child
// address, three for the PCI address and two for the length.
//
// The BARs must be where the entries say. The tree expects BAR1 at the start
// and BAR2 right after it. With another layout a child could fall inside a BAR
// that holds something else, and its driver would write to the wrong
// registers. So every byte of an entry must be assigned, or no child is used.
static oserr_t
__Rp1CheckRanges(
    _In_ const struct FdtResources*  rp1,
    _In_ const struct __Rp1Children* walk)
{
    uint64_t physical;
    oserr_t  status;

    if (!rp1->RangesLength || rp1->RangesLength % 28) {
        ERROR("__Rp1CheckRanges: node %u has malformed ranges", rp1->NodeOffset);
        return OS_EINVALPARAMS;
    }

    for (uint32_t offset = 0; offset < rp1->RangesLength; offset += 28) {
        uint64_t      child = FdtReadCells(rp1->Ranges + offset, 2);
        FdtPciSpace_t space = FDT_PCI_SPACE_FROM_ATTRIBUTES(FdtReadBe32(rp1->Ranges + offset + 8));
        uint64_t      target = FdtReadCells(rp1->Ranges + offset + 12, 2);
        uint64_t      length = FdtReadCells(rp1->Ranges + offset + 20, 2);

        // Reject ranges with no bytes or an end address too large for 64 bits.
        // Only memory ranges are supported here. PCI I/O ports use a separate
        // kind of address space.
        if (!length || length - 1 > UINT64_MAX - child ||
            length - 1 > UINT64_MAX - target ||
            (space != FdtPciSpaceMemory32 && space != FdtPciSpaceMemory64)) {
            ERROR("__Rp1CheckRanges: node %u range at byte %u is invalid", rp1->NodeOffset, offset);
            return OS_EINVALPARAMS;
        }

        status = FdtTranslatePciAddress(walk->Host, space, target, length, &physical);
        if (status != OS_EOK) {
            ERROR("__Rp1CheckRanges: node %u range at byte %u has no CPU address (%u)",
                rp1->NodeOffset, offset, status);
            return OS_EINVALPARAMS;
        }

        if (!__Rp1IsAssigned(walk, physical, length)) {
            ERROR("__Rp1CheckRanges: node %u range at byte %u is not covered by the BARs of the RP1",
                rp1->NodeOffset, offset);
            return OS_EINVALPARAMS;
        }
    }
    return OS_EOK;
}

static oserr_t
__Rp1TranslateRegister(
    _In_    const struct FdtResources* rp1,
    _In_    struct __Rp1Children*      walk,
    _In_    uint64_t                   address,
    _InOut_ struct FdtRp1Range*        resource)
{
    uint32_t matches = 0;
    uint64_t physical = 0;
    oserr_t  status;

    // Convert the child's address in two steps: RP1's "ranges" property maps it
    // to a PCI address, then the host converts that to a CPU physical address.
    // __Rp1CheckRanges has checked the entries.
    for (uint32_t offset = 0; offset < rp1->RangesLength; offset += 28) {
        uint64_t      child = FdtReadCells(rp1->Ranges + offset, 2);
        FdtPciSpace_t space = FDT_PCI_SPACE_FROM_ATTRIBUTES(FdtReadBe32(rp1->Ranges + offset + 8));
        uint64_t      target = FdtReadCells(rp1->Ranges + offset + 12, 2);
        uint64_t      length = FdtReadCells(rp1->Ranges + offset + 20, 2);
        
        if (!FdtContainsRange(child, length, address, resource->Length)) {
            continue;
        }
        
        // Exactly one range must map these child registers to CPU addresses.
        // Multiple matches would make it unclear which address to use.
        if (++matches != 1) {
            WARNING("__Rp1TranslateRegister: node %u has ambiguous register mappings", rp1->NodeOffset);
            return OS_EINVALPARAMS;
        }

        status = FdtTranslatePciAddress(
            walk->Host,
            space,
            target + (address - child),
            resource->Length,
            &physical
        );
        if (status != OS_EOK) {
            WARNING("__Rp1TranslateRegister: node %u PCI translation failed (%u)", rp1->NodeOffset, status);
            return OS_EINVALPARAMS;
        }
    }
    
    if (matches != 1) {
        WARNING("__Rp1TranslateRegister: node %u register range has no mapping", rp1->NodeOffset);
        return OS_EINVALPARAMS;
    }
    
    // The bus supplies assigned CPU ranges. Firmware validates full
    // containment without inspecting or changing the live PCI BAR state.
    for (uint32_t rangeIndex = 0; rangeIndex < walk->RangeCount; rangeIndex++) {
        if (FdtContainsRange(walk->Ranges[rangeIndex].Base,
                walk->Ranges[rangeIndex].Length, physical, resource->Length)) {
            resource->Base = physical;
            return OS_EOK;
        }
    }
    WARNING("__Rp1TranslateRegister: node %u registers are outside assigned RP1 memory", rp1->NodeOffset);
    return OS_EINVALPARAMS;
}

// Reads the registers and interrupts of one child. A failure says why in a
// warning, and the caller names the child in the error line.
static oserr_t
__Rp1ChildResources(
    _In_  const struct FdtResources* node,
    _In_  const struct FdtResources* rp1,
    _In_  struct __Rp1Children*      walk,
    _Out_ struct FdtRp1Device*       device)
{
    const uint8_t* interrupts;
    uint32_t       length;
    uint32_t       stride;
    oserr_t        status;

    if (node->Malformed || node->ParentMalformed) {
        WARNING("__Rp1ChildResources: node %u or its parent is malformed", node->NodeOffset);
        return OS_EINVALPARAMS;
    }

    // Each register entry contains a 64-bit address and a 64-bit length. Reject
    // incomplete entries or more entries than the output array can hold.
    if (!node->RegLength || node->RegLength % 16 ||
        node->RegLength / 16 > FDT_RP1_MAX_REGISTERS) {
        WARNING("__Rp1ChildResources: node %u register layout is invalid", node->NodeOffset);
        return OS_EINVALPARAMS;
    }
    
    device->Name = node->Name;
    device->Compatible = (const char*)node->Compatible;
    device->CompatibleLength = node->CompatibleLength;
    device->NodeOffset = node->NodeOffset;
    device->Controller = rp1->Phandle;
    device->RegisterCount = node->RegLength / 16;
    
    for (uint32_t i = 0; i < device->RegisterCount; i++) {
        // Child addresses are relative to RP1, so convert each one to the
        // physical address that the operating system can map.
        uint64_t address = FdtReadCells(node->Reg + i * 16, 2);
        device->Registers[i].Length = FdtReadCells(node->Reg + i * 16 + 8, 2);
        
        status = __Rp1TranslateRegister(rp1, walk, address, &device->Registers[i]);
        if (status != OS_EOK) {
            WARNING("__Rp1ChildResources: node %u register %u translation failed (%u)",
                node->NodeOffset, i, status);
            return status;
        }
    }

    interrupts = node->InterruptsExtended != NULL ? node->InterruptsExtended : node->Interrupts;
    length = node->InterruptsExtended != NULL ? node->InterruptsExtendedLength : node->InterruptsLength;
    
    // An "interrupts" entry contains two 32-bit values: source number and
    // trigger type. An "interrupts-extended" entry also includes a 32-bit
    // controller ID. Check that complete entries fit before reading them.
    stride = node->InterruptsExtended != NULL ? 12 : 8;
    if ((interrupts != NULL && !length) || length % stride ||
        length / stride > FDT_RP1_MAX_INTERRUPTS) {
        WARNING("__Rp1ChildResources: node %u interrupt layout is invalid", node->NodeOffset);
        return OS_EINVALPARAMS;
    }
    
    device->InterruptCount = length / stride;
    for (int32_t i = 0; i < device->InterruptCount; i++) {
        uint32_t offset = i * stride;
        uint32_t controller = node->InterruptParent;
        
        if (node->InterruptsExtended != NULL) {
            controller = FdtReadBe32(interrupts + offset);
            offset += 4;
        }
        
        // This code can route only interrupts raised by the RP1 controller.
        if (controller != rp1->Phandle) {
            WARNING("__Rp1ChildResources: node %u interrupt %u uses non-RP1 controller %u",
                node->NodeOffset, i, controller);
            return OS_ENOTSUPPORTED;
        }
        
        device->Interrupts[i].Controller = controller;
        device->Interrupts[i].Number = FdtReadBe32(interrupts + offset);
        device->Interrupts[i].Type = FdtReadBe32(interrupts + offset + 4);
        
        // Accept source numbers 0 through 60 and the two supported signal types:
        // a rising edge (a change from low to high) and a high level (the
        // signal stays high). The type uses the standard device tree encoding.
        if (device->Interrupts[i].Number >= FDT_RP1_INTERRUPT_COUNT ||
            (device->Interrupts[i].Type != FdtGicTriggerRisingEdge &&
             device->Interrupts[i].Type != FdtGicTriggerLevelHigh)) {
            WARNING("__Rp1ChildResources: node %u interrupt %u source %u type %u unsupported",
                node->NodeOffset, i, device->Interrupts[i].Number, device->Interrupts[i].Type);
            return OS_ENOTSUPPORTED;
        }
    }
    return OS_EOK;
}

static oserr_t
__Rp1VisitChild(
    _In_    const struct FdtResources* nodes,
    _In_    int                        depth,
    _In_    int                        busDepth,
    _InOut_ void*                      context)
{
    struct __Rp1Children*      walk = context;
    const struct FdtResources* node = &nodes[depth];
    const struct FdtResources* rp1 = &nodes[busDepth];
    const struct FdtResources* host = &nodes[busDepth - 1];
    struct FdtRp1Device        device = { 0 };
    oserr_t                    status;

    // Cell counts determine the layout of the addresses and interrupt entries.
    if (!rp1->Phandle || !rp1->IsInterruptController || rp1->InterruptCells != 2) {
        ERROR("__Rp1VisitChild: node %u has invalid interrupt-controller identity", rp1->NodeOffset);
        return OS_EINVALPARAMS;
    }
    if (rp1->AddressCells != 2 || rp1->SizeCells != 2 || host->AddressCells != 3) {
        ERROR("__Rp1VisitChild: node %u has invalid bus address layout", rp1->NodeOffset);
        return OS_EINVALPARAMS;
    }
    if (depth == busDepth) {
        walk->Controller = rp1->Phandle;
        return __Rp1CheckRanges(rp1, walk);
    }

    // The first walk checks the bus only. The children are read once, by the
    // walk that hands them out.
    if (walk->Callback == NULL) {
        return OS_EOK;
    }

    // Only return devices with a hardware type ("compatible") and register
    // ranges ("reg"). Other nodes may describe internal parts of a device.
    if (node->Compatible == NULL || node->Reg == NULL) {
        TRACE("__Rp1VisitChild: node %u lacks compatible or reg and is skipped", node->NodeOffset);
        return OS_EOK;
    }
    
    status = __Rp1ChildResources(node, rp1, walk, &device);
    if (status != OS_EOK) {
        // Only this child is wrong, so the walk goes on with the others.
        ERROR("__Rp1VisitChild: child %s (%u) is left out, its resources cannot be used (%u)",
            node->Name, node->NodeOffset, status);
        return OS_EOK;
    }

    TRACE("__Rp1VisitChild: node %u has %u registers and %u interrupts",
        node->NodeOffset, device.RegisterCount, device.InterruptCount);
    walk->Callback(&device, walk->Context);
    return OS_EOK;
}

oserr_t
FdtEnumerateRp1Children(
    _In_ const struct FdtPciHost*  host,
    _In_ const struct FdtRp1Range* ranges,
    _In_ uint32_t                  rangeCount,
    _In_ FdtRp1DeviceFn            callback,
    _In_ void*                     context)
{
    struct __Rp1Children walk = { 0 };
    struct FdtResources  controllerResources;
    oserr_t              status;

    TRACE("FdtEnumerateRp1Children(host=%p)", host);
    if (host == NULL || callback == NULL) {
        ERROR("FdtEnumerateRp1Children: missing host or callback");
        return OS_EINVALPARAMS;
    }
    
    if (rangeCount != 0 && ranges == NULL) {
        ERROR("FdtEnumerateRp1Children: domain %u has %u ranges but no range array",
            host->Segment, rangeCount);
        return OS_EINVALPARAMS;
    }
    
    for (uint32_t rangeIndex = 0; rangeIndex < rangeCount; rangeIndex++) {
        if (!ranges[rangeIndex].Length ||
            ranges[rangeIndex].Length - 1 > UINT64_MAX - ranges[rangeIndex].Base) {
            ERROR("FdtEnumerateRp1Children: range %u has an invalid extent", rangeIndex);
            return OS_EINVALPARAMS;
        }
    }

    walk.Host = host;
    walk.Ranges = ranges;
    walk.RangeCount = rangeCount;

    // Check the bus before calling the caller's callback: that there is one
    // RP1 bus, its interrupt controller, its address layout and its ranges, which
    // the BARs must cover. A bus that fails gives the caller no child at all.
    status = __WalkRp1(host, __Rp1VisitChild, &walk);
    if (status != OS_EOK) {
        WARNING("FdtEnumerateRp1Children: validation failed (%u)", status);
        return status;
    }

    // Confirm the controller ID names one valid firmware node before using it
    // in the child interrupt descriptions returned during emission.
    status = FdtFindResources(
        host->Tree,
        walk.Controller,
        &controllerResources
    );
    if (status != OS_EOK) {
        ERROR("FdtEnumerateRp1Children: controller %u lookup failed (%u)", walk.Controller, status);
        return status;
    }

    // The bus can be used. Read the children and hand out the usable ones.
    walk.Callback = callback;
    walk.Context = context;
    status = __WalkRp1(host, __Rp1VisitChild, &walk);
    if (status != OS_EOK) {
        WARNING("FdtEnumerateRp1Children: child emission failed (%u)", status);
        return status;
    }
    return OS_EOK;
}

// Removes every RP1 dma-ranges window whose PCI target overlaps the target
// of an earlier window. The first window in tree order wins, the way Linux
// resolves dma-ranges (it uses the first range that holds an address).
//
// The Raspberry Pi 5 and Compute Module 5 trees map RAM twice: RP1 address
// 0x10_0000_0000 and RP1 address 0 both reach PCI 0x10_0000_0000. Linux gives
// RP1 devices the first, high alias. On a Compute Module 5 the RP1 GEM could
// not read descriptors at low alias addresses (TSR.USED set, TBQPH 0), so
// only the alias that Linux uses is kept.
static void
__Rp1DropAliasWindows(
    _InOut_ FdtDmaBusWindows_t* windows)
{
    uint32_t count = 0;

    for (uint32_t j = 0; j < windows->Count; j++) {
        const FdtDmaWindow_t* window = &windows->Windows[j];
        uint64_t              end = window->ParentBase + (window->Length - 1);
        int                   alias = 0;

        for (uint32_t i = 0; i < count; i++) {
            const FdtDmaWindow_t* kept = &windows->Windows[i];
            uint64_t              keptEnd = kept->ParentBase + (kept->Length - 1);

            if (window->ParentBase <= keptEnd && kept->ParentBase <= end) {
                alias = 1;
                break;
            }
        }

        if (alias) {
            TRACE("__Rp1DropAliasWindows: window %u (RP1 0x%llx) aliases an earlier PCI target, dropped",
                j, (unsigned long long)window->ChildBase);
            continue;
        }
        windows->Windows[count++] = *window;
    }
    windows->Count = count;
}

static oserr_t
__Rp1DmaPath(
    _In_    const struct FdtResources* nodes,
    _In_    int                        depth,
    _InOut_ struct __Rp1DmaWalk*       walk)
{
    FdtDmaBusWindows_t child;
    oserr_t            status;

    if (nodes[depth].Malformed || nodes[depth].ParentMalformed) {
        ERROR("__Rp1DmaPath: child %u has malformed parent nodes", walk->ChildNode);
        return OS_EINVALPARAMS;
    }

    if (nodes[depth].Compatible == NULL || nodes[depth].Reg == NULL) {
        WARNING("__Rp1DmaPath: child %u lacks a device resource description", walk->ChildNode);
        return OS_ENOTSUPPORTED;
    }
    
    if (nodes[depth].DmaRanges != NULL) {
        // This resolver handles a direct DMA master, not another child bus.
        WARNING("__Rp1DmaPath: child %u is a bus rather than a direct DMA master", walk->ChildNode);
        return OS_ENOTSUPPORTED;
    }
    
    // Check every node from the root down to the RP1 child. The child itself
    // uses FdtDmaDeviceIsDirect, while buses above it use FdtDmaNodeIsDirect
    // so the PCI host and the RP1 bus below it are both accepted.
    for (int i = 0; i <= depth; i++) {
        enum FdtDmaIndirectReason reason;
        FdtDmaNode_t              description;
        bool                      direct;

        FdtDescribeDmaNode(&nodes[i], i == 0 ? NULL : &nodes[i - 1], &description);
        direct = i == depth ? FdtDmaDeviceIsDirect(&description, &reason) :
                              FdtDmaNodeIsDirect(&description, &reason);
        if (!direct) {
            WARNING("__Rp1DmaPath: child %u node %u is not on a direct DMA path (reason %u)",
                walk->ChildNode, nodes[i].NodeOffset, (uint32_t)reason);
            return reason == FdtDmaIndirectDisabled ? OS_ENOENT : OS_ENOTSUPPORTED;
        }
    }
    
    // Decode the RP1 bus (nodes[depth - 1]), which maps simple 2-cell RP1
    // addresses onto 3-cell PCI addresses on its parent PCI host.
    status = FdtDecodeDmaRanges(
        &nodes[depth - 1],
        FdtDmaAddressSimple,
        FdtDmaAddressPci,
        &child
    );
    if (status != OS_EOK) {
        WARNING("__Rp1DmaPath: child %u bus DMA ranges rejected (%u)", walk->ChildNode, status);
        return status;
    }

    // An empty dma-ranges (identity) has no windows to choose between.
    if (child.State == FdtDmaPropertyWindows) {
        __Rp1DropAliasWindows(&child);
    }

    status = FdtDmaCompose(&child, walk->Parent, &walk->Result);
    if (status != OS_EOK) {
        WARNING("__Rp1DmaPath: child %u DMA composition failed (%u)", walk->ChildNode, status);
        return status;
    }
    return OS_EOK;
}

static oserr_t
__Rp1DmaVisit(
    _In_    const struct FdtResources* nodes,
    _In_    int                        depth,
    _In_    int                        busDepth,
    _InOut_ void*                      context)
{
    struct __Rp1DmaWalk*       walk = context;
    const struct FdtResources* rp1 = &nodes[busDepth];
    const struct FdtResources* host = &nodes[busDepth - 1];
    oserr_t                    status;

    // DMA translation does not depend on the bus's interrupt controller or BARs.
    if (rp1->AddressCells != 2 || rp1->SizeCells != 2 || host->AddressCells != 3) {
        WARNING("__Rp1DmaVisit: node %u DMA address layout unsupported", rp1->NodeOffset);
        return OS_ENOTSUPPORTED;
    }
    
    if (depth != busDepth && nodes[depth].NodeOffset == walk->ChildNode) {
        walk->Found = 1;
        
        status = __Rp1DmaPath(nodes, depth, walk);
        if (status != OS_EOK) {
            WARNING("__Rp1DmaVisit: child %u DMA path rejected (%u)", walk->ChildNode, status);
            return status;
        }
    }
    return OS_EOK;
}

oserr_t
FdtComposeRp1Dma(
    _In_  const struct FdtPciHost* host,
    _In_  uint32_t                 childNode,
    _In_  const FdtDmaMap_t*       parent,
    _Out_ FdtDmaMap_t*             map)
{
    struct __Rp1DmaWalk walk = { 0 };
    oserr_t             status;

    TRACE("FdtComposeRp1Dma(host=%p, child=%u)", host, childNode);
    
    // Keep the child traversal independent of how the parent map was obtained.
    // A live host supplies configured ranges; firmware-only callers supply the
    // described ranges. The composer checks every extent before using it.
    if (host == NULL || parent == NULL || map == NULL) {
        ERROR("FdtComposeRp1Dma: missing host, parent map or output");
        return OS_EINVALPARAMS;
    }
    walk.ChildNode = childNode;
    walk.Parent = parent;
    
    status = __WalkRp1(host, __Rp1DmaVisit, &walk);
    if (status != OS_EOK) {
        WARNING("FdtComposeRp1Dma: child %u traversal failed (%u)", childNode, status);
        return status;
    }
    
    if (!walk.Found) {
        WARNING("FdtComposeRp1Dma: child %u is absent or disabled", childNode);
        return OS_ENOENT;
    }
    
    *map = walk.Result;
    TRACE("FdtComposeRp1Dma: child %u has %u DMA ranges", childNode, map->Count);
    return OS_EOK;
}
