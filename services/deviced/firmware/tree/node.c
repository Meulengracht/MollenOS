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
 * Builds the packed description of one device node. See node.h.
 *
 * The description is never stored. Each request builds it twice: once to
 * learn its length and child count, which the header carries, and once to
 * copy the requested window. Both runs walk the same unchanging tree, so they
 * produce the same bytes.
 */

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

oserr_t
FdtNodeDescriptionRead(
    _In_  const struct FdtTree* tree,
    _In_  uint32_t              node,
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
    uint32_t                   childCount;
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

    // First run: the length and the number of children. Nothing is copied.
    status = __EmitNode(tree, device, 0, 0, &measure, &childCount);
    if (status != OS_EOK) {
        return status;
    }

    if (measure.Position > DEVICE_FIRMWARE_NODE_MAX_LENGTH) {
        ERROR("FdtNodeDescriptionRead: node %u description has %llu bytes, the limit is %u",
              node, (unsigned long long)measure.Position, DEVICE_FIRMWARE_NODE_MAX_LENGTH);
        return OS_ENOTSUPPORTED;
    }

    if (offset > measure.Position) {
        ERROR("FdtNodeDescriptionRead: node %u offset %u is past the end of %u bytes",
              node, offset, (uint32_t)measure.Position);
        return OS_EINVALPARAMS;
    }

    // Second run: the same bytes, now with the header filled in, and the
    // requested window copied out.
    status = __EmitNode(tree, device, (uint32_t)measure.Position, childCount, &window, &written);
    if (status != OS_EOK) {
        return status;
    }

    *length = (uint32_t)measure.Position;
    *count = window.Count;
    return OS_EOK;
}
