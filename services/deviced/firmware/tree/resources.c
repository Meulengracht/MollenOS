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
#include <ddk/utils.h>
#include <stdlib.h>
#include <string.h>

#include <firmware/tree/decode-log.h>
#include <firmware/tree/tree-private.h>

static int
__FdtCellCountSupported(
    _In_ uint32_t count)
{
    return count != 0 && count <= 2;
}

// Address cells of a PCI bus node: the space word, then a 64-bit address.
#define __FDT_PCI_ADDRESS_CELLS 3U

static int
__FdtTranslateBusAddress(
    _In_    const struct FdtResources* bus,
    _In_    const struct FdtResources* parentBus,
    _In_    uint64_t                   length,
    _InOut_ uint64_t*                  address,
    _In_    int                        dma)
{
    const uint8_t* ranges;
    uint32_t       rangesLength;
    uint32_t       cells;

    if (bus->Malformed) {
        TRACE("__FdtTranslateBusAddress: bus node %u is malformed (dma %i)",
              bus->NodeOffset, dma);
        return 0;
    }
    
    if (parentBus->Malformed) {
        TRACE("__FdtTranslateBusAddress: parent node %u of bus %u is malformed (dma %i)",
              parentBus->NodeOffset, bus->NodeOffset, dma);
        return 0;
    }

    ranges = dma ? bus->DmaRanges : bus->Ranges;
    rangesLength = dma ? bus->DmaRangesLength : bus->RangesLength;
    if (dma && ranges == NULL) {
        return 1;
    }

    if (ranges == NULL) {
        TRACE("__FdtTranslateBusAddress: bus node %u has no ranges property",
              bus->NodeOffset);
        return 0;
    }
    
    if (rangesLength == 0) {
        return 1;
    }

    // A bus below a PCI host has a parent with three address cells (space,
    // then a 64-bit address). The generic walk can't translate through it:
    // the PCI code places what sits behind the host against the assigned
    // BARs, such as the RP1 bus of a Raspberry Pi 5 (bus/rp1/rp1.c). That is
    // expected for every child of such a bus, so it is not an error here.
    if (parentBus->AddressCells == __FDT_PCI_ADDRESS_CELLS && __FdtCellCountSupported(bus->AddressCells) &&
        __FdtCellCountSupported(bus->SizeCells)) {
        TRACE("__FdtTranslateBusAddress: bus %u is behind PCI host %u, left to the PCI code",
              bus->NodeOffset, parentBus->NodeOffset);
        return 0;
    }

    if (!__FdtCellCountSupported(bus->AddressCells) ||
        !__FdtCellCountSupported(parentBus->AddressCells) ||
        !__FdtCellCountSupported(bus->SizeCells)) {
        ERROR("__FdtTranslateBusAddress: bus %u to parent %u has unsupported %s cells "
              "(address %u, parent address %u, size %u)",
              bus->NodeOffset, parentBus->NodeOffset, dma ? "dma-ranges" : "ranges",
              bus->AddressCells, parentBus->AddressCells, bus->SizeCells);
        return 0;
    }

    cells = bus->AddressCells + parentBus->AddressCells + bus->SizeCells;
    if (rangesLength % (cells * 4) != 0) {
        ERROR("__FdtTranslateBusAddress: bus %u property %s has length %u, stride %u",
              bus->NodeOffset, dma ? "dma-ranges" : "ranges", rangesLength, cells * 4);
        return 0;
    }

    for (uint32_t offset = 0; offset < rangesLength; offset += cells * 4) {
        uint64_t parentAddress;
        uint64_t child = FdtReadCells(ranges + offset, bus->AddressCells);
        uint64_t parent = FdtReadCells(
            ranges + offset + bus->AddressCells * 4,
            parentBus->AddressCells
        );
        uint64_t size = FdtReadCells(
            ranges + offset +
                (bus->AddressCells + parentBus->AddressCells) * 4,
            bus->SizeCells
        );

        if (!FdtContainsRange(child, size, *address, length)) {
            continue;
        }

        if (*address - child > UINT64_MAX - parent) {
            ERROR("__FdtTranslateBusAddress: bus %u property %s entry at byte %u "
                  "overflows the parent address",
                  bus->NodeOffset, dma ? "dma-ranges" : "ranges", offset);
            return 0;
        }

        parentAddress = parent + (*address - child);
        if (length == 0 || length - 1 > UINT64_MAX - parentAddress) {
            ERROR("__FdtTranslateBusAddress: bus %u property %s entry at byte %u "
                  "has an invalid parent range",
                  bus->NodeOffset, dma ? "dma-ranges" : "ranges", offset);
            return 0;
        }

        *address = parentAddress;
        return 1;
    }
    TRACE("__FdtTranslateBusAddress: bus %u property %s has no matching range",
          bus->NodeOffset, dma ? "dma-ranges" : "ranges");
    return 0;
}

int
FdtTranslateAddress(
    _In_    const struct FdtResources* nodes,
    _In_    int                        depth,
    _In_    uint64_t                   length,
    _InOut_ uint64_t*                  address,
    _In_    int                        dma)
{
    int translated;

    if (nodes[depth].Malformed) {
        TRACE("FdtTranslateAddress: node %u at depth %i is malformed (dma %i)",
              nodes[depth].NodeOffset, depth, dma);
        return 0;
    }

    for (; depth > 0; depth--) {
        translated = __FdtTranslateBusAddress(
            &nodes[depth],
            &nodes[depth - 1],
            length,
            address,
            dma
        );
        if (!translated) {
            return 0;
        }
    }
    
    if (length == 0) {
        TRACE("FdtTranslateAddress: node %u cannot translate an empty range (dma %i)",
              nodes[depth].NodeOffset, dma);
        return 0;
    }

    if (length - 1 > UINT64_MAX - *address) {
        ERROR("FdtTranslateAddress: translated range overflows at node %u (dma %i)",
              nodes[depth].NodeOffset, dma);
        return 0;
    }
    return 1;
}

oserr_t
FdtNameIndex(
    _In_  const uint8_t* names,
    _In_  uint32_t       length,
    _In_  const char*    name,
    _Out_ uint32_t*      indexOut,
    _Out_ uint32_t*      countOut)
{
    uint32_t       offset = 0;
    uint32_t       count = 0;
    uint32_t       selected = UINT32_MAX;
    const uint8_t* end;

    if (length && names == NULL) {
        FDT_DECODE_ERROR("FdtNameIndex: missing names data for %s (%u bytes)", name, length);
        return OS_EINVALPARAMS;
    }

    while (offset < length) {
        end = memchr(names + offset, 0, length - offset);
        if (end == NULL || end == names + offset) {
            FDT_DECODE_ERROR("FdtNameIndex: malformed names entry at byte %u for %s", offset, name);
            return OS_EINVALPARAMS;
        }

        if (!strcmp((const char*)names + offset, name)) {
            if (selected != UINT32_MAX) {
                FDT_DECODE_ERROR("FdtNameIndex: duplicate resource name %s", name);
                return OS_EINVALPARAMS;
            }
            selected = count;
        }
        offset = (uint32_t)(end - names) + 1;
        count++;
    }

    *indexOut = selected;
    *countOut = count;
    if (selected == UINT32_MAX) {
        return OS_ENOENT;
    }
    return OS_EOK;
}

int
FdtContainsRange(
    _In_ uint64_t base,
    _In_ uint64_t length,
    _In_ uint64_t child,
    _In_ uint64_t childLength)
{
    return childLength && child >= base && child - base < length &&
            childLength <= length - (child - base);
}

/**
 * @brief Decode the numeric and flag properties for a node.
 *
 * The caller must validate numeric properties as four bytes and controller
 * flags as empty properties before calling. device_type is checked here
 * against the complete zero-terminated strings "memory" and "pci".
 */
static int
__ResourceScalarProperty(
    _InOut_ struct FdtResources* node,
    _In_    const char*          name,
    _In_    const uint8_t*       value,
    _In_    uint32_t             length)
{
    if (!strcmp(name, "#address-cells")) {
        node->AddressCells = FdtReadBe32(value);
        node->HasAddressCells = 1;
    } else if (!strcmp(name, "#size-cells")) {
        node->SizeCells = FdtReadBe32(value);
    } else if (!strcmp(name, "#interrupt-cells")) {
        node->HasInterruptCells = 1;
        node->InterruptCells = FdtReadBe32(value);
    } else if (!strcmp(name, "#reset-cells")) {
        node->HasResetCells = 1;
        node->ResetCells = FdtReadBe32(value);
    } else if (!strcmp(name, "#clock-cells")) {
        node->HasClockCells = 1;
        node->ClockCells = FdtReadBe32(value);
    } else if (!strcmp(name, "#msi-cells")) {
        node->MsiCells = FdtReadBe32(value);
    } else if (!strcmp(name, "interrupt-parent")) {
        node->InterruptParent = FdtReadBe32(value);
    } else if (!strcmp(name, "interrupt-controller")) {
        node->IsInterruptController = 1;
    } else if (!strcmp(name, "msi-controller")) {
        node->IsMsiController = 1;
    } else if (!strcmp(name, "device_type")) {
        node->IsMemory = length == 7 && !memcmp(value, "memory", 7);
        node->IsPci = length == 4 && !memcmp(value, "pci", 4);
    } else {
        return 0;
    }
    return 1;
}

static int
__ResourceDataProperty(
    _InOut_ struct FdtResources* node,
    _In_    const char*          name,
    _In_    const uint8_t*       value,
    _In_    uint32_t             length)
{
    if (!strcmp(name, "reg")) {
        node->Reg = value;
        node->RegLength = length;
    } else if (!strcmp(name, "ranges")) {
        node->Ranges = value;
        node->RangesLength = length;
    } else if (!strcmp(name, "dma-ranges")) {
        node->DmaRanges = value;
        node->DmaRangesLength = length;
    } else if (!strcmp(name, "resets")) {
        node->Resets = value;
        node->ResetsLength = length;
    } else if (!strcmp(name, "reset-names")) {
        node->ResetNames = value;
        node->ResetNamesLength = length;
    } else if (!strcmp(name, "clocks")) {
        node->Clocks = value;
        node->ClocksLength = length;
    } else if (!strcmp(name, "clock-names")) {
        node->ClockNames = value;
        node->ClockNamesLength = length;
    } else if (!strcmp(name, "msi-parent")) {
        node->MsiParent = value;
        node->MsiParentLength = length;
    } else if (!strcmp(name, "msi-ranges")) {
        node->MsiRanges = value;
        node->MsiRangesLength = length;
    } else if (!strcmp(name, "interrupts")) {
        node->Interrupts = value;
        node->InterruptsLength = length;
    } else if (!strcmp(name, "interrupts-extended")) {
        node->InterruptsExtended = value;
        node->InterruptsExtendedLength = length;
    } else if (!strcmp(name, "interrupt-names")) {
        node->InterruptNames = value;
        node->InterruptNamesLength = length;
    } else {
        return 0;
    }
    return 1;
}

static oserr_t
__ResourceProperty(
    _InOut_ void*       context,
    _In_    const char* name,
    _In_    const void* property,
    _In_    uint32_t    length)
{
    struct FdtResources* node = context;
    const uint8_t*       value = property;

    if ((!strcmp(name, "#address-cells") || !strcmp(name, "#size-cells")) && length != 4) {
        WARNING("__ResourceProperty: node %u property %s has invalid length %u",
                node->NodeOffset, name, length);
        node->Malformed = 1;
        return OS_EOK;
    }

    if ((!strcmp(name, "#interrupt-cells") || !strcmp(name, "#reset-cells")) && length != 4) {
        WARNING("__ResourceProperty: node %u property %s has invalid length %u",
                node->NodeOffset, name, length);
        node->Malformed = 1;
        return OS_EOK;
    }

    if (!strcmp(name, "#clock-cells") && length != 4) {
        WARNING("__ResourceProperty: node %u property %s has invalid length %u",
                node->NodeOffset, name, length);
        node->Malformed = 1;
        return OS_EOK;
    }

    if ((!strcmp(name, "#msi-cells") || !strcmp(name, "interrupt-parent")) && length != 4) {
        WARNING("__ResourceProperty: node %u property %s has invalid length %u",
                node->NodeOffset, name, length);
        node->Malformed = 1;
        return OS_EOK;
    }

    if ((!strcmp(name, "interrupt-controller") || !strcmp(name, "msi-controller")) && length) {
        WARNING("__ResourceProperty: node %u property %s has invalid length %u",
                node->NodeOffset, name, length);
        node->Malformed = 1;
        return OS_EOK;
    }

    if (__ResourceScalarProperty(node, name, value, length)) {
        return OS_EOK;
    }

    __ResourceDataProperty(node, name, value, length);
    return OS_EOK;
}

oserr_t
FdtRawRegister(
    _In_  const struct FdtResources* node,
    _In_  unsigned int              index,
    _Out_ uint64_t*                  base,
    _Out_ uint64_t*                  length)
{
    uint32_t ac = node->ParentAddressCells;
    uint32_t sc = node->ParentSizeCells;
    uint32_t stride = (ac + sc) * 4;

    if (!__FdtCellCountSupported(ac) || !__FdtCellCountSupported(sc)) {
        TRACE("FdtRawRegister: node %u reg index %u has unsupported parent cells "
              "(address %u, size %u)", node->NodeOffset, index, ac, sc);
        return OS_EINVALPARAMS;
    }

    if (!node->RegLength) {
        TRACE("FdtRawRegister: node %u has no reg data for index %u",
              node->NodeOffset, index);
        return OS_EINVALPARAMS;
    }

    if (node->RegLength % stride) {
        ERROR("FdtRawRegister: node %u reg index %u has length %u, stride %u",
              node->NodeOffset, index, node->RegLength, stride);
        return OS_EINVALPARAMS;
    }
    
    if (index >= node->RegLength / stride) {
        TRACE("FdtRawRegister: node %u reg index %u exceeds the %u entries",
              node->NodeOffset, index, node->RegLength / stride);
        return OS_EINVALPARAMS;
    }

    *base = FdtReadCells(node->Reg + index * stride, ac);
    *length = FdtReadCells(node->Reg + index * stride + ac * 4, sc);
    return OS_EOK;
}

void
FdtDecodeResources(
    _In_    const struct FdtNode* view,
    _InOut_ struct FdtResources*  nodes,
    _In_    int                  index)
{
    struct FdtResources* node = &nodes[index];
    int                  translated;

    memset(node, 0, sizeof(*node));
    node->View = *view;
    node->Name = view->Name;
    node->NodeOffset = view->NodeOffset;
    node->Phandle = view->Phandle;
    node->Malformed = view->Malformed;
    node->Disabled = view->Disabled;
    node->ParentDisabled = view->ParentDisabled;
    node->ParentMalformed = index &&
            (nodes[index - 1].Malformed || nodes[index - 1].ParentMalformed);
    node->AddressCells = 2;
    node->SizeCells = 1;
    node->Compatible = FdtProperty(view, "compatible", &node->CompatibleLength);
    node->IsSimpleBus = FdtCompatible(view, "simple-bus");
    
    if (index) {
        node->ParentAddressCells = nodes[index - 1].AddressCells;
        node->ParentSizeCells = nodes[index - 1].SizeCells;
        // Find the interrupt parent the same way Linux does. A parent node
        // with #interrupt-cells is the interrupt parent, even when it also
        // has an interrupt-parent property. That property names the parent
        // node's own controller (a PCIe host under the GIC, for example).
        // The node's own interrupt-parent property, read below, replaces
        // this value.
        node->InterruptParent = nodes[index - 1].HasInterruptCells ?
                nodes[index - 1].Phandle : nodes[index - 1].InterruptParent;
    }

    for (size_t property = 0; property < view->PropertyCount; property++) {
        __ResourceProperty(
            node,
            view->Properties[property].Name,
            view->Properties[property].Value,
            view->Properties[property].Length
        );
    }

    node->RegisterStatus = FdtRawRegister(
        node,
        0,
        &node->PhysicalBase,
        &node->PhysicalLength
    );
    if (node->RegisterStatus != OS_EOK) {
        // Many nodes have no CPU register range. The caller decides whether
        // that matters for this device and can report it with context.
        return;
    }

    if (!index) {
        WARNING("FdtDecodeResources: root node %u has a reg range with no parent bus",
                node->NodeOffset);
        node->RegisterStatus = OS_EINVALPARAMS;
        return;
    }

    translated = FdtTranslateAddress(
        nodes,
        index - 1,
        node->PhysicalLength,
        &node->PhysicalBase,
        0
    );
    if (!translated) {
        node->RegisterStatus = OS_EINVALPARAMS;
    }
}

oserr_t
FdtWalkResources(
    _In_    const struct FdtTree* tree,
    _In_    FdtResourceFn         visitor,
    _InOut_ void*                 context)
{
    return FdtVisitSubtree(
        tree,
        tree->Entries[0].Resources.NodeOffset,
        visitor,
        context
    );
}

// Finds the first entry of the phandle index, which is sorted by phandle,
// that holds the given phandle. Returns PhandleCount when no node has it.
static size_t
__PhandleIndexFind(
    _In_ const struct FdtTree* tree,
    _In_ uint32_t              phandle)
{
    size_t low = 0;
    size_t high = tree->PhandleCount;

    while (low < high) {
        size_t middle = low + (high - low) / 2;
        if (tree->PhandleIndex[middle]->Resources.Phandle < phandle) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }

    if (low == tree->PhandleCount || tree->PhandleIndex[low]->Resources.Phandle != phandle) {
        return tree->PhandleCount;
    }
    return low;
}

int
FdtPhandleIsDisabled(
    _In_ const struct FdtTree* tree,
    _In_ uint32_t              phandle)
{
    const struct FdtResources* result;
    size_t                     index;

    if (!phandle) {
        return 0;
    }

    index = __PhandleIndexFind(tree, phandle);
    if (index == tree->PhandleCount) {
        return 0;
    }

    result = &tree->PhandleIndex[index]->Resources;
    return result->Disabled || result->ParentDisabled;
}

oserr_t
FdtFindResources(
    _In_  const struct FdtTree* tree,
    _In_  uint32_t              phandle,
    _Out_ struct FdtResources*  resources)
{
    const struct FdtResources* result;
    size_t                     index;

    if (!phandle) {
        FDT_DECODE_ERROR("FdtFindResources: phandle 0 is invalid (%u)", OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    index = __PhandleIndexFind(tree, phandle);
    if (index == tree->PhandleCount) {
        FDT_DECODE_WARNING("FdtFindResources: phandle %u was not found (%u)", phandle, OS_ENOENT);
        return OS_ENOENT;
    }
    
    if (index + 1 < tree->PhandleCount && tree->PhandleIndex[index + 1]->Resources.Phandle == phandle) {
        FDT_DECODE_ERROR("FdtFindResources: nodes %u and %u have duplicate phandle %u (%u)",
                         tree->PhandleIndex[index]->Resources.NodeOffset,
                         tree->PhandleIndex[index + 1]->Resources.NodeOffset, phandle, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }
    
    result = &tree->PhandleIndex[index]->Resources;
    if (result->Malformed || result->ParentMalformed) {
        FDT_DECODE_ERROR("FdtFindResources: phandle %u node %u or its parent is malformed (%u)",
                         phandle, result->NodeOffset, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }
    
    if (result->Disabled || result->ParentDisabled) {
        TRACE("FdtFindResources: phandle %u node %u or its parent is disabled (%u)",
                         phandle, result->NodeOffset, OS_ENOENT);
        return OS_ENOENT;
    }
    
    *resources = *result;
    return OS_EOK;
}

oserr_t
FdtNextReference(
    _In_    const struct FdtTree* tree,
    _In_    const uint8_t*        cells,
    _In_    uint32_t              length,
    _In_    const char*           cellsName,
    _In_    uint32_t              inheritedPhandle,
    _InOut_ uint32_t*             offset,
    _Out_   struct FdtResources*  resources,
    _Out_   const uint8_t**       arguments)
{
    struct FdtResources result;
    uint32_t            cursor = *offset;
    uint32_t            phandle = inheritedPhandle;
    uint32_t            count;
    oserr_t             status;

    if (cells == NULL || (length & 3)) {
        FDT_DECODE_ERROR("FdtNextReference: invalid %s reference at byte %u of %u",
            cellsName, cursor, length);
        return OS_EINVALPARAMS;
    }

    if (cursor >= length || (cursor & 3)) {
        FDT_DECODE_ERROR("FdtNextReference: invalid %s reference at byte %u of %u",
            cellsName, cursor, length);
        return OS_EINVALPARAMS;
    }

    if (!inheritedPhandle) {
        phandle = FdtReadBe32(cells + cursor);
        cursor += 4;
    }

    status = FdtFindResources(tree, phandle, &result);
    if (status != OS_EOK) {
        FDT_DECODE_WARNING("FdtNextReference: %s resource %u unavailable (%u)", cellsName, phandle, status);
        return status;
    }

    status = FdtScalar(&result.View, cellsName, &count);
    if (status != OS_EOK) {
        FDT_DECODE_ERROR("FdtNextReference: resource %u lacks usable %s (%u)", phandle, cellsName, status);
        return OS_EINVALPARAMS;
    }

    if (count > 16 || count * 4 > length - cursor ||
        (inheritedPhandle && !count)) {
        FDT_DECODE_ERROR("FdtNextReference: resource %u has invalid %s argument count %u",
            phandle, cellsName, count);
        return OS_EINVALPARAMS;
    }

    *resources = result;
    *arguments = cells + cursor;
    *offset = cursor + count * 4;
    return OS_EOK;
}
