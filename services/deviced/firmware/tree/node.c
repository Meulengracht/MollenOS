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
 * Builds the packed description of one device node, or of the node and the
 * nodes below it. See node.h.
 *
 * The description is never stored. Each request builds it twice: once to
 * learn its length and its count of children or of nodes, which the header
 * carries, and once to copy the requested window. Both runs walk the same
 * unchanging tree, so they produce the same bytes. Only the requested window
 * is written to memory, so a description of up to 32 KiB never needs more
 * than the 1 KiB chunk of the request.
 */

#include <firmware/tree/decode-log.h>
#include <firmware/tree/node.h>
#include <ddk/utils.h>
#include <string.h>

/**
 * @brief Where the description is being written.
 * Position counts every byte produced so far, also those outside the window.
 * The bytes from Offset up to Offset + Capacity are copied to Buffer, and
 * Count says how many were copied. Buffer is NULL while only the length is
 * measured.
 */
struct __NodeWriter {
    uint64_t Position;
    uint32_t Offset;
    uint8_t* Buffer;
    uint32_t Capacity;
    uint32_t Count;
};

/**
 * @brief State of the walk over the node's direct children.
 * Depth is the depth of the node itself in the walk, or -1 before the first
 * visit. Count is the number of children found.
 */
struct __NodeChildren {
    struct __NodeWriter* Writer;
    int                  Depth;
    uint32_t             Count;
};

/**
 * @brief State of one walk over the node set of a device (FdtNodeSetVisit).
 * Base is the tree depth of the device's own node, or -1 before the first
 * visit. Depth is the deepest level below the device's node that is
 * visited. Indexes[level] is the index of the last node visited at that
 * level, where the next node one level deeper finds its parent. Count is the
 * number of nodes visited so far. Status is the first failure, which ends the
 * walk.
 */
struct __NodeSetWalk {
    FdtNodeSetFn Visit;
    void*        Context;
    int          Base;
    uint32_t     Depth;
    uint32_t     Indexes[DEVICE_FIRMWARE_NODE_MAX_DEPTH + 1];
    uint32_t     Count;
    oserr_t      Status;
};

/**
 * @brief Where __EmitSetNode writes the nodes of a version 2 description.
 */
struct __NodeEmit {
    const struct FdtTree* Tree;
    struct __NodeWriter*  Writer;
};

static void
__Emit(
    _InOut_ struct __NodeWriter* writer,
    _In_    const void*          data,
    _In_    uint32_t             length)
{
    uint64_t windowEnd = (uint64_t)writer->Offset + writer->Capacity;
    uint64_t start;
    uint64_t end;

    // Copy only the part of these bytes that falls inside the window. A NULL
    // data pointer writes zero bytes, which is how padding is produced.
    if (writer->Buffer != NULL) {
        start = writer->Position > writer->Offset ? writer->Position : writer->Offset;
        end = writer->Position + length < windowEnd ? writer->Position + length : windowEnd;
        if (start < end) {
            if (data != NULL) {
                memcpy(
                    writer->Buffer + (start - writer->Offset),
                    (const uint8_t*)data + (start - writer->Position),
                    (size_t)(end - start)
                );
            } else {
                memset(writer->Buffer + (start - writer->Offset), 0, (size_t)(end - start));
            }
            writer->Count += (uint32_t)(end - start);
        }
    }
    writer->Position += length;
}

static void
__EmitU32(
    _InOut_ struct __NodeWriter* writer,
    _In_    uint32_t             value)
{
    __Emit(writer, &value, sizeof(value));
}

static void
__EmitPadded(
    _InOut_ struct __NodeWriter* writer,
    _In_    const void*          data,
    _In_    uint32_t             length)
{
    __Emit(writer, data, length);
    __Emit(writer, NULL, ((length + 3U) & ~3U) - length);
}

static void
__EmitChild(
    _In_    const struct FdtResources* nodes,
    _In_    int                        depth,
    _InOut_ void*                      context)
{
    struct __NodeChildren*     children = context;
    const struct FdtResources* child = &nodes[depth];
    uint32_t                   flags = 0;
    uint32_t                   nameLength;

    // The first visit is the node itself. Only its direct children are
    // described.
    if (children->Depth < 0) {
        children->Depth = depth;
        return;
    }

    if (depth != children->Depth + 1) {
        return;
    }

    if (!child->Disabled) {
        flags |= DEVICE_FIRMWARE_CHILD_ENABLED;
    }
    if (child->Reg != NULL) {
        flags |= DEVICE_FIRMWARE_CHILD_HAS_REG;
    }

    nameLength = (uint32_t)strlen(child->Name) + 1;
    __EmitU32(children->Writer, nameLength);
    __EmitU32(children->Writer, flags);
    __EmitPadded(children->Writer, child->Name, nameLength);
    children->Count++;
}

static oserr_t
__EmitNode(
    _In_    const struct FdtTree*      tree,
    _In_    const struct FdtResources* node,
    _In_    uint32_t                   length,
    _In_    uint32_t                   childCount,
    _InOut_ struct __NodeWriter*       writer,
    _Out_   uint32_t*                  childrenFound)
{
    struct DeviceFirmwareNodeHeader header = {
        .Version = DEVICE_FIRMWARE_NODE_VERSION,
        .Length = length,
        .ParentAddressCells = node->ParentAddressCells,
        .ParentSizeCells = node->ParentSizeCells,
        .PropertyCount = (uint32_t)node->View.PropertyCount,
        .ChildCount = childCount
    };
    struct __NodeChildren children = {
        .Writer = writer,
        .Depth = -1
    };
    oserr_t status;

    __Emit(writer, &header, sizeof(header));
    for (size_t i = 0; i < node->View.PropertyCount; i++) {
        const struct FdtProperty* property = &node->View.Properties[i];
        uint32_t                  nameLength = (uint32_t)strlen(property->Name) + 1;

        __EmitU32(writer, nameLength);
        __EmitU32(writer, property->Length);
        __EmitPadded(writer, property->Name, nameLength);
        __EmitPadded(writer, property->Value, property->Length);
    }

    status = FdtVisitSubtree(tree, node->NodeOffset, __EmitChild, &children);
    if (status != OS_EOK) {
        ERROR("__EmitNode: node %u children could not be visited (%u)", node->NodeOffset, status);
        return status;
    }
    *childrenFound = children.Count;
    return OS_EOK;
}

// Visits one node of the subtree for FdtNodeSetVisit. Nodes deeper than the
// asked depth are passed over, and so is every node once one has failed.
static void
__NodeSetVisit(
    _In_    const struct FdtResources* nodes,
    _In_    int                        depth,
    _InOut_ void*                      context)
{
    struct __NodeSetWalk*      walk = context;
    const struct FdtResources* node = &nodes[depth];
    uint32_t                   level;
    uint32_t                   parent;
    oserr_t                    status;

    if (walk->Status != OS_EOK) {
        return;
    }

    // The first visit is the device's own node, at level 0.
    if (walk->Base < 0) {
        walk->Base = depth;
    }
    level = (uint32_t)(depth - walk->Base);
    if (level > walk->Depth) {
        return;
    }

    // Cell counts that could not be read would give the children of the
    // node wrong "reg" sizes, so the whole set is refused, the same way a
    // malformed device node is.
    if (node->Malformed) {
        FDT_DECODE_ERROR("__NodeSetVisit: node %u (%s), %u levels below the device, is malformed",
                         node->NodeOffset, node->Name, level);
        walk->Status = OS_EINVALPARAMS;
        return;
    }

    parent = level == 0 ? DEVICE_FIRMWARE_NODE_NO_PARENT : walk->Indexes[level - 1];
    status = walk->Visit(node, level, walk->Count, parent, walk->Context);
    if (status != OS_EOK) {
        walk->Status = status;
        return;
    }
    walk->Indexes[level] = walk->Count++;
}

oserr_t
FdtNodeSetVisit(
    _In_      const struct FdtTree* tree,
    _In_      uint32_t              node,
    _In_      uint32_t              depth,
    _In_      FdtNodeSetFn          visit,
    _In_      void*                 context,
    _Out_Opt_ uint32_t*             nodeCount)
{
    struct __NodeSetWalk walk = {
        .Visit = visit,
        .Context = context,
        .Base = -1,
        .Depth = depth,
        .Status = OS_EOK
    };
    oserr_t status;

    if (visit == NULL || depth > DEVICE_FIRMWARE_NODE_MAX_DEPTH) {
        FDT_DECODE_ERROR("FdtNodeSetVisit: node %u has no visitor or asks for depth %u, the limit is %u",
                         node, depth, DEVICE_FIRMWARE_NODE_MAX_DEPTH);
        return OS_EINVALPARAMS;
    }

    status = FdtVisitSubtree(tree, node, __NodeSetVisit, &walk);
    if (status != OS_EOK) {
        FDT_DECODE_ERROR("FdtNodeSetVisit: node %u subtree could not be visited (%u)", node, status);
        return status;
    }

    // The visitor, or __NodeSetVisit for a malformed node, logged the node
    // that failed.
    if (walk.Status != OS_EOK) {
        return walk.Status;
    }
    if (nodeCount != NULL) {
        *nodeCount = walk.Count;
    }
    return OS_EOK;
}

// Writes one node of a version 2 description: its record, its name and its
// own version 1 description, which is measured first, as the record carries
// its length.
static oserr_t
__EmitSetNode(
    _In_ const struct FdtResources* node,
    _In_ uint32_t                   level,
    _In_ uint32_t                   index,
    _In_ uint32_t                   parent,
    _In_ void*                      context)
{
    struct __NodeEmit*                  emit = context;
    struct DeviceFirmwareTreeNodeHeader record;
    struct __NodeWriter                 measure = { 0 };
    uint32_t                            childCount;
    uint32_t                            written;
    oserr_t                             status;

    _CRT_UNUSED(index);

    status = __EmitNode(emit->Tree, node, 0, 0, &measure, &childCount);
    if (status != OS_EOK) {
        return status;
    }

    // A disabled node is described too, with the enabled flag clear, so a
    // driver can tell a disabled node from a missing one. A node below a
    // disabled node counts as disabled. The device's own node is enabled, or
    // the request was refused before this run.
    record.Parent = parent;
    record.Depth = level;
    record.Flags = 0;
    if (!node->Disabled && !node->ParentDisabled) {
        record.Flags |= DEVICE_FIRMWARE_NODE_ENABLED;
    }
    if (node->Reg != NULL) {
        record.Flags |= DEVICE_FIRMWARE_NODE_HAS_REG;
    }
    record.NameLength = (uint32_t)strlen(node->Name) + 1;
    record.Length = (uint32_t)measure.Position;

    __Emit(emit->Writer, &record, sizeof(record));
    __EmitPadded(emit->Writer, node->Name, record.NameLength);
    return __EmitNode(emit->Tree, node, record.Length, childCount, emit->Writer, &written);
}

// Writes a version 2 description: the header, then the node set of the
// device down to depth levels, as FdtNodeSetVisit walks it.
static oserr_t
__EmitSet(
    _In_    const struct FdtTree*      tree,
    _In_    const struct FdtResources* device,
    _In_    uint32_t                   depth,
    _In_    uint32_t                   length,
    _In_    uint32_t                   nodeCount,
    _InOut_ struct __NodeWriter*       writer,
    _Out_   uint32_t*                  nodesFound)
{
    struct DeviceFirmwareTreeHeader header = {
        .Version = DEVICE_FIRMWARE_TREE_VERSION,
        .Length = length,
        .Depth = depth,
        .NodeCount = nodeCount
    };
    struct __NodeEmit emit = {
        .Tree = tree,
        .Writer = writer
    };

    // FdtNodeSetVisit logs its own failures and those of the nodes.
    __Emit(writer, &header, sizeof(header));
    return FdtNodeSetVisit(tree, device->NodeOffset, depth, __EmitSetNode, &emit, nodesFound);
}

// Writes the description that the depth asks for: version 1 for depth 0, and
// version 2 for a deeper set. count is the child count of version 1 or the
// node count of version 2, and countFound receives the count found.
static oserr_t
__EmitDescription(
    _In_    const struct FdtTree*      tree,
    _In_    const struct FdtResources* device,
    _In_    uint32_t                   depth,
    _In_    uint32_t                   length,
    _In_    uint32_t                   count,
    _InOut_ struct __NodeWriter*       writer,
    _Out_   uint32_t*                  countFound)
{
    if (depth == 0) {
        return __EmitNode(tree, device, length, count, writer, countFound);
    }
    return __EmitSet(tree, device, depth, length, count, writer, countFound);
}

oserr_t
FdtNodeDescriptionRead(
    _In_  const struct FdtTree* tree,
    _In_  uint32_t              node,
    _In_  uint32_t              depth,
    _In_  uint32_t              offset,
    _Out_ uint8_t*              buffer,
    _In_  uint32_t              capacity,
    _Out_ uint32_t*             length,
    _Out_ uint32_t*             count)
{
    const struct FdtResources* device = FdtTreeNode(tree, node);
    struct __NodeWriter        measure = { 0 };
    struct __NodeWriter        window = {
        .Offset = offset,
        .Buffer = buffer,
        .Capacity = capacity
    };
    uint32_t                   found;
    uint32_t                   written;
    oserr_t                    status;

    if (buffer == NULL || length == NULL || count == NULL) {
        ERROR("FdtNodeDescriptionRead: node %u has a missing output pointer", node);
        return OS_EINVALPARAMS;
    }

    if (device == NULL || device->Malformed || device->ParentMalformed) {
        ERROR("FdtNodeDescriptionRead: node %u is missing or malformed", node);
        return OS_EINVALPARAMS;
    }

    if (device->Disabled || device->ParentDisabled) {
        TRACE("FdtNodeDescriptionRead: node %u is disabled", node);
        return OS_ENOENT;
    }

    // First run: the length, and the number of children or of nodes. Nothing
    // is copied. FdtNodeSetVisit refuses a depth above the limit.
    status = __EmitDescription(tree, device, depth, 0, 0, &measure, &found);
    if (status != OS_EOK) {
        return status;
    }

    // The whole description fits, or none of it is handed out.
    if (measure.Position > DEVICE_FIRMWARE_NODE_MAX_LENGTH) {
        ERROR("FdtNodeDescriptionRead: node %u (%s) description at depth %u has %llu bytes, the limit is %u",
              node, device->Name, depth, (unsigned long long)measure.Position, DEVICE_FIRMWARE_NODE_MAX_LENGTH);
        return OS_ENOTSUPPORTED;
    }

    if (offset > measure.Position) {
        ERROR("FdtNodeDescriptionRead: node %u offset %u is past the end of %u bytes",
              node, offset, (uint32_t)measure.Position);
        return OS_EINVALPARAMS;
    }

    // Second run: the same bytes, now with the header filled in, and the
    // requested window copied out.
    status = __EmitDescription(tree, device, depth, (uint32_t)measure.Position, found, &window, &written);
    if (status != OS_EOK) {
        return status;
    }

    *length = (uint32_t)measure.Position;
    *count = window.Count;
    return OS_EOK;
}
