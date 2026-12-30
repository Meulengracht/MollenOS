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
 * Wrapper for OSIOCTLREQUEST_FIRMWARE_NODE, and the checks and accessors for
 * the description it returns: the device's own node (version 1), or the node
 * and the nodes below it (version 2). The layouts are described in
 * ddk/devices/firmware_node.h.
 *
 * Logging: every refused answer or description is logged once, with the
 * values that failed the check. An accessor logs only a malformed property.
 * An absent property is a normal answer and is not logged.
 */

#include <ddk/byteorder.h>
#include <ddk/devices/firmware_node.h>
#include <os/syslog.h>
#include <os/device.h>
#include <stdlib.h>
#include <string.h>

// Size of the two 32-bit fields that start every record.
#define __RECORD_HEADER_SIZE 8U

static uint32_t
__NodeReadU32(
    _In_ const uint8_t* bytes)
{
    uint32_t value;

    // Records are 4-byte aligned inside the description, but the caller's
    // buffer may not be, so the value is copied out.
    memcpy(&value, bytes, sizeof(value));
    return value;
}

static uint32_t
__RecordPadded(
    _In_ uint32_t length)
{
    return (length + 3U) & ~3U;
}

/**
 * @brief Check one record at offset and return the offset after it.
 * ValueLength is zero for a child record, whose second field is its flags.
 */
static oserr_t
__CheckRecord(
    _In_  const uint8_t* data,
    _In_  uint32_t       length,
    _In_  uint32_t       offset,
    _In_  int            isProperty,
    _Out_ uint32_t*      nextOut)
{
    const uint8_t* name;
    uint32_t       nameLength;
    uint32_t       valueLength = 0;
    uint32_t       left;
    uint32_t       size;

    left = length - offset;
    if (left < __RECORD_HEADER_SIZE) {
        ERROR("__CheckRecord: record at byte %u has %u bytes left, its header needs %u",
              offset, left, __RECORD_HEADER_SIZE);
        return OS_EPROTOCOL;
    }

    nameLength = __NodeReadU32(data + offset);
    if (isProperty) {
        valueLength = __NodeReadU32(data + offset + 4);
    }
    left -= __RECORD_HEADER_SIZE;

    // Compare against what is left before padding, so a huge length cannot
    // wrap around when it is rounded up.
    if (nameLength < 2 || nameLength > left || valueLength > left) {
        ERROR("__CheckRecord: record at byte %u has name length %u and value length %u, %u bytes left",
              offset, nameLength, valueLength, left);
        return OS_EPROTOCOL;
    }

    size = __RecordPadded(nameLength);
    if (size > left || __RecordPadded(valueLength) > left - size) {
        ERROR("__CheckRecord: record at byte %u with padding does not fit in %u bytes", offset, left);
        return OS_EPROTOCOL;
    }
    size += __RecordPadded(valueLength);

    // The name must be non-empty and end exactly at its terminating zero:
    // the first zero byte is the last byte of the name.
    name = data + offset + __RECORD_HEADER_SIZE;
    if (memchr(name, 0, nameLength) != name + nameLength - 1) {
        ERROR("__CheckRecord: record at byte %u has a name that does not end at byte %u of %u",
              offset, nameLength - 1, nameLength);
        return OS_EPROTOCOL;
    }

    *nextOut = offset + __RECORD_HEADER_SIZE + size;
    return OS_EOK;
}

static const char*
__RecordName(
    _In_ const DeviceFirmwareNode_t* node,
    _In_ uint32_t                    offset)
{
    return (const char*)node->Data + offset + __RECORD_HEADER_SIZE;
}

static uint32_t
__NextProperty(
    _In_ const DeviceFirmwareNode_t* node,
    _In_ uint32_t                    offset)
{
    uint32_t nameLength = __NodeReadU32(node->Data + offset);
    uint32_t valueLength = __NodeReadU32(node->Data + offset + 4);

    return offset + __RECORD_HEADER_SIZE + __RecordPadded(nameLength) + __RecordPadded(valueLength);
}

oserr_t
DeviceFirmwareNodeParse(
    _In_  const void*           data,
    _In_  size_t                length,
    _Out_ DeviceFirmwareNode_t* node)
{
    struct DeviceFirmwareNodeHeader header;
    DeviceFirmwareNode_t            result;
    const uint8_t*                  bytes = data;
    uint32_t                        offset;
    uint32_t                        next;
    oserr_t                         status;

    if (data == NULL || node == NULL) {
        ERROR("DeviceFirmwareNodeParse: missing description %p or node %p", data, node);
        return OS_EINVALPARAMS;
    }

    if (length < sizeof(header) || length > DEVICE_FIRMWARE_NODE_MAX_LENGTH) {
        ERROR("DeviceFirmwareNodeParse: description has %zu bytes, expected %zu to %u",
              length, sizeof(header), DEVICE_FIRMWARE_NODE_MAX_LENGTH);
        return OS_EPROTOCOL;
    }

    memcpy(&header, data, sizeof(header));
    if (header.Version != DEVICE_FIRMWARE_NODE_VERSION || header.Length != length) {
        ERROR("DeviceFirmwareNodeParse: header has version %u and length %u, expected version %u and length %zu",
              header.Version, header.Length, DEVICE_FIRMWARE_NODE_VERSION, length);
        return OS_EPROTOCOL;
    }

    result = (DeviceFirmwareNode_t) {
        .Data = bytes,
        .Length = (uint32_t)length,
        .ParentAddressCells = header.ParentAddressCells,
        .ParentSizeCells = header.ParentSizeCells,
        .PropertyCount = header.PropertyCount,
        .ChildCount = header.ChildCount
    };

    // Every record is at least eight bytes, so a count the length cannot hold
    // is refused here and the loops below stay bounded.
    offset = sizeof(header);
    if (header.PropertyCount > (result.Length - offset) / __RECORD_HEADER_SIZE ||
        header.ChildCount > (result.Length - offset) / __RECORD_HEADER_SIZE) {
        ERROR("DeviceFirmwareNodeParse: %u properties and %u children cannot fit in %u bytes",
              header.PropertyCount, header.ChildCount, result.Length);
        return OS_EPROTOCOL;
    }

    for (uint32_t i = 0; i < header.PropertyCount; i++) {
        status = __CheckRecord(bytes, result.Length, offset, 1, &next);
        if (status != OS_EOK) {
            ERROR("DeviceFirmwareNodeParse: property %u at byte %u is malformed (%u)", i, offset, status);
            return status;
        }

        // A name that appears twice would make lookups depend on order.
        for (uint32_t earlier = sizeof(header); earlier < offset; earlier = __NextProperty(&result, earlier)) {
            if (!strcmp(__RecordName(&result, earlier), __RecordName(&result, offset))) {
                ERROR("DeviceFirmwareNodeParse: property %s appears twice, at bytes %u and %u",
                      __RecordName(&result, offset), earlier, offset);
                return OS_EPROTOCOL;
            }
        }
        offset = next;
    }

    result.ChildOffset = offset;
    for (uint32_t i = 0; i < header.ChildCount; i++) {
        status = __CheckRecord(bytes, result.Length, offset, 0, &next);
        if (status != OS_EOK) {
            ERROR("DeviceFirmwareNodeParse: child %u at byte %u is malformed (%u)", i, offset, status);
            return status;
        }
        offset = next;
    }

    // Nothing may follow the last record.
    if (offset != result.Length) {
        ERROR("DeviceFirmwareNodeParse: the records end at byte %u of %u", offset, result.Length);
        return OS_EPROTOCOL;
    }

    *node = result;
    return OS_EOK;
}

/**
 * @brief Check the chunk deviced answered for the given offset.
 * length is the description length the first answer reported.
 */
static oserr_t
__CheckChunk(
    _In_ uuid_t                                  device,
    _In_ const struct DeviceFirmwareNodeRequest* request,
    _In_ uint32_t                                offset,
    _In_ uint32_t                                length)
{
    if (request->Length != length) {
        ERROR("DeviceFirmwareNodeRead: device %u chunk at offset %u reports length %u, the first reported %u",
              device, offset, request->Length, length);
        return OS_EPROTOCOL;
    }

    // An empty chunk before the end would never finish the read.
    if (request->Count == 0 || request->Count > DEVICE_FIRMWARE_NODE_CHUNK_SIZE ||
        request->Count > length - offset) {
        ERROR("DeviceFirmwareNodeRead: device %u chunk at offset %u has %u bytes, %u of %u are left",
              device, offset, request->Count, length - offset, length);
        return OS_EPROTOCOL;
    }
    return OS_EOK;
}

/**
 * @brief Ask deviced for the whole description at a depth, one chunk per
 * request. On success dataOut receives an allocation of lengthOut bytes. On
 * failure nothing is left allocated.
 */
static oserr_t
__ReadDescription(
    _In_  uuid_t                            device,
    _In_  uint32_t                          depth,
    _In_  struct DeviceFirmwareNodeRequest* request,
    _Out_ uint8_t**                         dataOut,
    _Out_ uint32_t*                         lengthOut)
{
    uint8_t* data = NULL;
    uint32_t length = 0;
    uint32_t offset = 0;
    oserr_t  status;

    // The first answer gives the length. Every later chunk must report the
    // same length and continue exactly where the previous one ended.
    do {
        memset(request, 0, sizeof(struct DeviceFirmwareNodeRequest));
        request->Offset = offset;
        request->Depth = depth;
        status = OSDeviceIOCtl(device, OSIOCTLREQUEST_FIRMWARE_NODE, request, sizeof(struct DeviceFirmwareNodeRequest));
        if (status != OS_EOK) {
            ERROR("DeviceFirmwareNodeRead: device %u request at offset %u and depth %u failed (%u)",
                  device, offset, depth, status);
            goto error;
        }

        if (data == NULL) {
            length = request->Length;
            if (length < sizeof(struct DeviceFirmwareNodeHeader) || length > DEVICE_FIRMWARE_NODE_MAX_LENGTH) {
                ERROR("DeviceFirmwareNodeRead: device %u reports length %u, expected %zu to %u",
                      device, length, sizeof(struct DeviceFirmwareNodeHeader), DEVICE_FIRMWARE_NODE_MAX_LENGTH);
                status = OS_EPROTOCOL;
                goto error;
            }

            data = malloc(length);
            if (data == NULL) {
                ERROR("DeviceFirmwareNodeRead: device %u description of %u bytes cannot be allocated",
                      device, length);
                status = OS_EOOM;
                goto error;
            }
        }

        status = __CheckChunk(device, request, offset, length);
        if (status != OS_EOK) {
            goto error;
        }

        memcpy(data + offset, &request->Data[0], request->Count);
        offset += request->Count;
    } while (offset < length);

    *dataOut = data;
    *lengthOut = length;
    return OS_EOK;

error:
    free(data);
    return status;
}

oserr_t
DeviceFirmwareNodeRead(
    _In_  uuid_t                device,
    _Out_ DeviceFirmwareNode_t* node)
{
    struct DeviceFirmwareNodeRequest* request;
    uint8_t*                          data;
    uint32_t                          length;
    oserr_t                           status;

    if (node == NULL) {
        ERROR("DeviceFirmwareNodeRead: device %u has no output node", device);
        return OS_EINVALPARAMS;
    }

    // The request holds a whole chunk, too large for a small driver stack.
    request = malloc(sizeof(struct DeviceFirmwareNodeRequest));
    if (request == NULL) {
        ERROR("DeviceFirmwareNodeRead: device %u request cannot be allocated", device);
        return OS_EOOM;
    }

    status = __ReadDescription(device, 0, request, &data, &length);
    free(request);
    if (status != OS_EOK) {
        return status;
    }

    status = DeviceFirmwareNodeParse(data, length, node);
    if (status != OS_EOK) {
        ERROR("DeviceFirmwareNodeRead: device %u description of %u bytes is malformed (%u)",
              device, length, status);
        free(data);
        return status;
    }
    return OS_EOK;
}

void
DeviceFirmwareNodeDestroy(
    _In_ DeviceFirmwareNode_t* node)
{
    if (node == NULL) {
        return;
    }

    free((void*)node->Data);
    memset(node, 0, sizeof(DeviceFirmwareNode_t));
}

const uint8_t*
DeviceFirmwareNodeProperty(
    _In_      const DeviceFirmwareNode_t* node,
    _In_      const char*                 name,
    _Out_Opt_ uint32_t*                   length)
{
    uint32_t offset = sizeof(struct DeviceFirmwareNodeHeader);

    if (node == NULL || node->Data == NULL || name == NULL) {
        return NULL;
    }

    for (uint32_t i = 0; i < node->PropertyCount; i++) {
        if (!strcmp(__RecordName(node, offset), name)) {
            uint32_t nameLength = __NodeReadU32(node->Data + offset);

            if (length != NULL) {
                *length = __NodeReadU32(node->Data + offset + 4);
            }
            return node->Data + offset + __RECORD_HEADER_SIZE + __RecordPadded(nameLength);
        }
        offset = __NextProperty(node, offset);
    }
    return NULL;
}

oserr_t
DeviceFirmwareNodePropertyName(
    _In_  const DeviceFirmwareNode_t* node,
    _In_  uint32_t                    index,
    _Out_ const char**                name)
{
    uint32_t offset = sizeof(struct DeviceFirmwareNodeHeader);

    if (node == NULL || node->Data == NULL || name == NULL) {
        ERROR("DeviceFirmwareNodePropertyName: missing node %p or output %p", node, name);
        return OS_EINVALPARAMS;
    }

    if (index >= node->PropertyCount) {
        return OS_ENOENT;
    }

    // DeviceFirmwareNodeParse checked every record, so the walk stays inside
    // the description.
    for (uint32_t i = 0; i < index; i++) {
        offset = __NextProperty(node, offset);
    }
    *name = __RecordName(node, offset);
    return OS_EOK;
}

oserr_t
DeviceFirmwareNodeFlag(
    _In_  const DeviceFirmwareNode_t* node,
    _In_  const char*                 name,
    _Out_ bool*                       present)
{
    uint32_t length;

    if (present == NULL) {
        ERROR("DeviceFirmwareNodeFlag: property %s has no output", name != NULL ? name : "(null)");
        return OS_EINVALPARAMS;
    }

    if (DeviceFirmwareNodeProperty(node, name, &length) == NULL) {
        *present = false;
        return OS_EOK;
    }

    // A boolean property has no value. One that carries a value is not what
    // the binding describes.
    if (length != 0) {
        ERROR("DeviceFirmwareNodeFlag: property %s has %u bytes, expected none", name, length);
        return OS_EINVALPARAMS;
    }
    *present = true;
    return OS_EOK;
}

oserr_t
DeviceFirmwareNodeU32(
    _In_  const DeviceFirmwareNode_t* node,
    _In_  const char*                 name,
    _Out_ uint32_t*                   value)
{
    const uint8_t* bytes;
    uint32_t       length;

    if (value == NULL) {
        ERROR("DeviceFirmwareNodeU32: property %s has no output", name != NULL ? name : "(null)");
        return OS_EINVALPARAMS;
    }

    bytes = DeviceFirmwareNodeProperty(node, name, &length);
    if (bytes == NULL) {
        return OS_ENOENT;
    }

    if (length != 4) {
        ERROR("DeviceFirmwareNodeU32: property %s has %u bytes, expected 4", name, length);
        return OS_EINVALPARAMS;
    }
    *value = DDKReadBe32(bytes);
    return OS_EOK;
}

oserr_t
DeviceFirmwareNodeStringIndex(
    _In_  const DeviceFirmwareNode_t* node,
    _In_  const char*                 name,
    _In_  const char*                 entry,
    _Out_ uint32_t*                   index,
    _Out_ uint32_t*                   count)
{
    const uint8_t* names;
    const uint8_t* end;
    uint32_t       length;
    uint32_t       offset = 0;
    uint32_t       entries = 0;
    uint32_t       selected = UINT32_MAX;

    if (entry == NULL || index == NULL || count == NULL) {
        ERROR("DeviceFirmwareNodeStringIndex: property %s has a missing entry or output",
              name != NULL ? name : "(null)");
        return OS_EINVALPARAMS;
    }

    names = DeviceFirmwareNodeProperty(node, name, &length);
    if (names == NULL) {
        return OS_ENOENT;
    }

    while (offset < length) {
        end = memchr(names + offset, 0, length - offset);
        if (end == NULL || end == names + offset) {
            ERROR("DeviceFirmwareNodeStringIndex: property %s has an empty or unterminated entry at byte %u",
                  name, offset);
            return OS_EINVALPARAMS;
        }

        if (!strcmp((const char*)names + offset, entry)) {
            if (selected != UINT32_MAX) {
                ERROR("DeviceFirmwareNodeStringIndex: property %s holds %s twice", name, entry);
                return OS_EINVALPARAMS;
            }
            selected = entries;
        }
        offset = (uint32_t)(end - names) + 1;
        entries++;
    }

    *index = selected;
    *count = entries;
    return selected == UINT32_MAX ? OS_ENOENT : OS_EOK;
}

oserr_t
DeviceFirmwareNodeChild(
    _In_  const DeviceFirmwareNode_t* node,
    _In_  uint32_t                    index,
    _Out_ DeviceFirmwareNodeChild_t*  child)
{
    uint32_t offset;

    if (node == NULL || node->Data == NULL || child == NULL) {
        ERROR("DeviceFirmwareNodeChild: missing node %p or child %p", node, child);
        return OS_EINVALPARAMS;
    }

    if (index >= node->ChildCount) {
        return OS_ENOENT;
    }

    // Child records have no value, so each one is its header and its name.
    offset = node->ChildOffset;
    for (uint32_t i = 0; i < index; i++) {
        offset += __RECORD_HEADER_SIZE + __RecordPadded(__NodeReadU32(node->Data + offset));
    }

    child->Name = __RecordName(node, offset);
    child->Flags = __NodeReadU32(node->Data + offset + 4);
    return OS_EOK;
}

// Reads a value of one or two big-endian cells, the most significant first.
static uint64_t
__ReadCells(
    _In_ const uint8_t* bytes,
    _In_ uint32_t       cells)
{
    uint64_t value = 0;

    for (uint32_t i = 0; i < cells; i++) {
        value = (value << 32) | DDKReadBe32(bytes + 4 * i);
    }
    return value;
}

oserr_t
DeviceFirmwareNodeReg(
    _In_  const DeviceFirmwareNode_t* node,
    _In_  uint32_t                    index,
    _Out_ uint64_t*                   address,
    _Out_ uint64_t*                   size)
{
    const uint8_t* reg;
    uint32_t       length;
    uint32_t       entrySize;

    if (node == NULL || node->Data == NULL || address == NULL || size == NULL) {
        ERROR("DeviceFirmwareNodeReg: missing node %p, address %p or size %p", node, address, size);
        return OS_EINVALPARAMS;
    }

    // An address needs at least one cell, and neither value may be wider
    // than the 64 bits it is read into.
    if (node->ParentAddressCells == 0 || node->ParentAddressCells > 2 || node->ParentSizeCells > 2) {
        ERROR("DeviceFirmwareNodeReg: the parent uses %u address and %u size cells, 1 to 2 and 0 to 2 are supported",
              node->ParentAddressCells, node->ParentSizeCells);
        return OS_ENOTSUPPORTED;
    }

    reg = DeviceFirmwareNodeProperty(node, "reg", &length);
    if (reg == NULL) {
        return OS_ENOENT;
    }

    entrySize = (node->ParentAddressCells + node->ParentSizeCells) * 4;
    if (length == 0 || length % entrySize != 0) {
        ERROR("DeviceFirmwareNodeReg: reg has %u bytes, which is no whole number of %u-byte entries",
              length, entrySize);
        return OS_EINVALPARAMS;
    }

    if (index >= length / entrySize) {
        return OS_ENOENT;
    }

    reg += index * entrySize;
    *address = __ReadCells(reg, node->ParentAddressCells);
    *size = __ReadCells(reg + node->ParentAddressCells * 4, node->ParentSizeCells);
    return OS_EOK;
}

/******************************************************************************
 * Version 2: the device's own node and the nodes below it.
 *****************************************************************************/

/**
 * @brief Where a walk over the nodes of a version 2 description is.
 * Offset is where the next node record starts and Index the index of that
 * node. LastAtDepth[d] is the index of the last node seen at depth d, or
 * DEVICE_FIRMWARE_NODE_NO_PARENT, so the next node finds the one node it may
 * name as its parent: the last node one level up.
 */
struct __TreeWalk {
    const uint8_t* Data;
    uint32_t       Length;
    uint32_t       Depth;
    uint32_t       Offset;
    uint32_t       Index;
    uint32_t       LastAtDepth[DEVICE_FIRMWARE_NODE_MAX_DEPTH + 1];
};

static void
__TreeWalkStart(
    _Out_ struct __TreeWalk* walk,
    _In_  const uint8_t*     data,
    _In_  uint32_t           length,
    _In_  uint32_t           depth)
{
    walk->Data = data;
    walk->Length = length;
    walk->Depth = depth;
    walk->Offset = sizeof(struct DeviceFirmwareTreeHeader);
    walk->Index = 0;
    for (uint32_t level = 0; level <= DEVICE_FIRMWARE_NODE_MAX_DEPTH; level++) {
        walk->LastAtDepth[level] = DEVICE_FIRMWARE_NODE_NO_PARENT;
    }
}

// Checks that a node record names the right parent and depth. The first
// node is the device's own node. Every later node is one level below the
// last node seen one level up, which is how a tree comes out in firmware
// order: a parent always before its children.
static oserr_t
__CheckTreePlace(
    _In_ const struct __TreeWalk*                   walk,
    _In_ const struct DeviceFirmwareTreeNodeHeader* record)
{
    if (walk->Index == 0) {
        if (record->Parent != DEVICE_FIRMWARE_NODE_NO_PARENT || record->Depth != 0) {
            ERROR("__CheckTreePlace: the first node has parent %u and depth %u, expected none and 0",
                  record->Parent, record->Depth);
            return OS_EPROTOCOL;
        }
        return OS_EOK;
    }

    if (record->Depth == 0 || record->Depth > walk->Depth ||
        record->Parent != walk->LastAtDepth[record->Depth - 1] ||
        record->Parent == DEVICE_FIRMWARE_NODE_NO_PARENT) {
        ERROR("__CheckTreePlace: node %u has parent %u and depth %u, which do not follow the nodes before it",
              walk->Index, record->Parent, record->Depth);
        return OS_EPROTOCOL;
    }
    return OS_EOK;
}

/**
 * @brief Check the next node of a walk and step past it.
 * Fills node with the checked node. The walk is left unchanged on failure.
 */
static oserr_t
__TreeWalkNext(
    _InOut_ struct __TreeWalk*        walk,
    _Out_   DeviceFirmwareTreeNode_t* node)
{
    struct DeviceFirmwareTreeNodeHeader record;
    DeviceFirmwareNode_t                description;
    const uint8_t*                      name;
    uint32_t                            left = walk->Length - walk->Offset;
    uint32_t                            nameSize;
    oserr_t                             status;

    if (left < sizeof(record)) {
        ERROR("__TreeWalkNext: node %u at byte %u has %u bytes left, its record needs %zu",
              walk->Index, walk->Offset, left, sizeof(record));
        return OS_EPROTOCOL;
    }
    memcpy(&record, walk->Data + walk->Offset, sizeof(record));
    left -= sizeof(record);

    // Compare against what is left before padding, so a huge length cannot
    // wrap around when it is rounded up. DeviceFirmwareNodeParse below only
    // accepts a version 1 description of whole 4-byte words, so the next
    // record stays aligned.
    if (record.NameLength < 2 || record.NameLength > left || __RecordPadded(record.NameLength) > left ||
        record.Length > left - __RecordPadded(record.NameLength)) {
        ERROR("__TreeWalkNext: node %u at byte %u has name length %u and length %u, %u bytes left",
              walk->Index, walk->Offset, record.NameLength, record.Length, left);
        return OS_EPROTOCOL;
    }
    nameSize = __RecordPadded(record.NameLength);

    name = walk->Data + walk->Offset + sizeof(record);
    if (memchr(name, 0, record.NameLength) != name + record.NameLength - 1) {
        ERROR("__TreeWalkNext: node %u at byte %u has a name that does not end at byte %u of %u",
              walk->Index, walk->Offset, record.NameLength - 1, record.NameLength);
        return OS_EPROTOCOL;
    }

    status = __CheckTreePlace(walk, &record);
    if (status != OS_EOK) {
        return status;
    }

    status = DeviceFirmwareNodeParse(name + nameSize, record.Length, &description);
    if (status != OS_EOK) {
        ERROR("__TreeWalkNext: node %u description at byte %u is malformed (%u)",
              walk->Index, walk->Offset + (uint32_t)sizeof(record) + nameSize, status);
        return status;
    }

    node->Node = description;
    node->Name = (const char*)name;
    node->Index = walk->Index;
    node->Parent = record.Parent;
    node->Depth = record.Depth;
    node->Flags = record.Flags;

    // This node starts a new branch at its depth, so the deeper levels of the
    // branch before it are closed.
    walk->LastAtDepth[record.Depth] = walk->Index;
    for (uint32_t level = record.Depth + 1; level <= DEVICE_FIRMWARE_NODE_MAX_DEPTH; level++) {
        walk->LastAtDepth[level] = DEVICE_FIRMWARE_NODE_NO_PARENT;
    }
    walk->Offset += (uint32_t)sizeof(record) + nameSize + record.Length;
    walk->Index++;
    return OS_EOK;
}

oserr_t
DeviceFirmwareTreeParse(
    _In_  const void*           data,
    _In_  size_t                length,
    _Out_ DeviceFirmwareTree_t* tree)
{
    struct DeviceFirmwareTreeHeader header;
    struct __TreeWalk               walk;
    DeviceFirmwareTreeNode_t        node;
    uint32_t                        smallestNode;
    oserr_t                         status;

    if (data == NULL || tree == NULL) {
        ERROR("DeviceFirmwareTreeParse: missing description %p or tree %p", data, tree);
        return OS_EINVALPARAMS;
    }

    if (length < sizeof(header) || length > DEVICE_FIRMWARE_NODE_MAX_LENGTH) {
        ERROR("DeviceFirmwareTreeParse: description has %zu bytes, expected %zu to %u",
              length, sizeof(header), DEVICE_FIRMWARE_NODE_MAX_LENGTH);
        return OS_EPROTOCOL;
    }

    memcpy(&header, data, sizeof(header));
    if (header.Version != DEVICE_FIRMWARE_TREE_VERSION || header.Length != length ||
        header.Depth == 0 || header.Depth > DEVICE_FIRMWARE_NODE_MAX_DEPTH) {
        ERROR("DeviceFirmwareTreeParse: header has version %u, length %u and depth %u, expected version %u, "
              "length %zu and depth 1 to %u", header.Version, header.Length, header.Depth,
              DEVICE_FIRMWARE_TREE_VERSION, length, DEVICE_FIRMWARE_NODE_MAX_DEPTH);
        return OS_EPROTOCOL;
    }

    // Every node is at least its record, a name of one word and a version 1
    // header, so a count the length cannot hold is refused here and the loop
    // below stays bounded.
    smallestNode = (uint32_t)(sizeof(struct DeviceFirmwareTreeNodeHeader) + 4 +
                              sizeof(struct DeviceFirmwareNodeHeader));
    if (header.NodeCount == 0 || header.NodeCount > (header.Length - sizeof(header)) / smallestNode) {
        ERROR("DeviceFirmwareTreeParse: %u nodes cannot fit in %u bytes", header.NodeCount, header.Length);
        return OS_EPROTOCOL;
    }

    __TreeWalkStart(&walk, data, header.Length, header.Depth);
    for (uint32_t i = 0; i < header.NodeCount; i++) {
        status = __TreeWalkNext(&walk, &node);
        if (status != OS_EOK) {
            ERROR("DeviceFirmwareTreeParse: node %u is malformed (%u)", i, status);
            return status;
        }
    }

    // Nothing may follow the last node.
    if (walk.Offset != header.Length) {
        ERROR("DeviceFirmwareTreeParse: the nodes end at byte %u of %u", walk.Offset, header.Length);
        return OS_EPROTOCOL;
    }

    *tree = (DeviceFirmwareTree_t) {
        .Data = data,
        .Length = header.Length,
        .Depth = header.Depth,
        .NodeCount = header.NodeCount
    };
    return OS_EOK;
}

oserr_t
DeviceFirmwareTreeNodeAt(
    _In_  const DeviceFirmwareTree_t* tree,
    _In_  uint32_t                    index,
    _Out_ DeviceFirmwareTreeNode_t*   node)
{
    struct __TreeWalk        walk;
    DeviceFirmwareTreeNode_t result;
    oserr_t                  status;

    if (tree == NULL || tree->Data == NULL || node == NULL) {
        ERROR("DeviceFirmwareTreeNodeAt: missing tree %p or node %p", tree, node);
        return OS_EINVALPARAMS;
    }

    if (index >= tree->NodeCount) {
        return OS_ENOENT;
    }

    // Records differ in size, so the walk starts at the first node. The tree
    // was checked, so a failure here means the caller changed its bytes.
    __TreeWalkStart(&walk, tree->Data, tree->Length, tree->Depth);
    do {
        status = __TreeWalkNext(&walk, &result);
        if (status != OS_EOK) {
            ERROR("DeviceFirmwareTreeNodeAt: node %u of a checked tree is malformed (%u)", walk.Index, status);
            return status;
        }
    } while (result.Index != index);

    *node = result;
    return OS_EOK;
}

oserr_t
DeviceFirmwareTreeFindPhandle(
    _In_  const DeviceFirmwareTree_t* tree,
    _In_  uint32_t                    phandle,
    _Out_ DeviceFirmwareTreeNode_t*   node)
{
    static const char* const names[] = { "phandle", "linux,phandle" };

    struct __TreeWalk        walk;
    DeviceFirmwareTreeNode_t candidate;
    DeviceFirmwareTreeNode_t result = { 0 };
    int                      found = 0;
    uint32_t                 value;
    oserr_t                  status;

    if (tree == NULL || tree->Data == NULL || node == NULL) {
        ERROR("DeviceFirmwareTreeFindPhandle: missing tree %p or node %p", tree, node);
        return OS_EINVALPARAMS;
    }

    // The device tree specification keeps 0 and 0xFFFFFFFF out of use, so a
    // property cell holding either names no node.
    if (phandle == 0 || phandle == 0xFFFFFFFFU) {
        ERROR("DeviceFirmwareTreeFindPhandle: phandle 0x%x names no node", phandle);
        return OS_EINVALPARAMS;
    }

    // Every node is compared, so a phandle that two nodes hold is found
    // whichever node comes first.
    __TreeWalkStart(&walk, tree->Data, tree->Length, tree->Depth);
    for (uint32_t i = 0; i < tree->NodeCount; i++) {
        status = __TreeWalkNext(&walk, &candidate);
        if (status != OS_EOK) {
            ERROR("DeviceFirmwareTreeFindPhandle: node %u of a checked tree is malformed (%u)", i, status);
            return status;
        }

        for (size_t j = 0; j < sizeof(names) / sizeof(names[0]); j++) {
            // A phandle property that is not one cell does not match. The
            // accessor logs it.
            if (DeviceFirmwareNodeU32(&candidate.Node, names[j], &value) != OS_EOK || value != phandle) {
                continue;
            }

            if (found && result.Index != candidate.Index) {
                ERROR("DeviceFirmwareTreeFindPhandle: phandle 0x%x is held by nodes %u (%s) and %u (%s)",
                      phandle, result.Index, result.Name, candidate.Index, candidate.Name);
                return OS_EPROTOCOL;
            }
            result = candidate;
            found = 1;
        }
    }

    if (!found) {
        return OS_ENOENT;
    }
    *node = result;
    return OS_EOK;
}

oserr_t
DeviceFirmwareTreeRead(
    _In_  uuid_t                device,
    _In_  uint32_t              depth,
    _Out_ DeviceFirmwareTree_t* tree)
{
    struct DeviceFirmwareNodeRequest* request;
    uint8_t*                          data;
    uint32_t                          length;
    oserr_t                           status;

    if (tree == NULL) {
        ERROR("DeviceFirmwareTreeRead: device %u has no output tree", device);
        return OS_EINVALPARAMS;
    }

    // Depth 0 is the node alone, which DeviceFirmwareNodeRead reads.
    if (depth == 0 || depth > DEVICE_FIRMWARE_NODE_MAX_DEPTH) {
        ERROR("DeviceFirmwareTreeRead: device %u asks for depth %u, 1 to %u are allowed",
              device, depth, DEVICE_FIRMWARE_NODE_MAX_DEPTH);
        return OS_EINVALPARAMS;
    }

    // The request holds a whole chunk, too large for a small driver stack.
    request = malloc(sizeof(struct DeviceFirmwareNodeRequest));
    if (request == NULL) {
        ERROR("DeviceFirmwareTreeRead: device %u request cannot be allocated", device);
        return OS_EOOM;
    }

    status = __ReadDescription(device, depth, request, &data, &length);
    free(request);
    if (status != OS_EOK) {
        return status;
    }

    status = DeviceFirmwareTreeParse(data, length, tree);
    if (status != OS_EOK) {
        ERROR("DeviceFirmwareTreeRead: device %u description of %u bytes at depth %u is malformed (%u)",
              device, length, depth, status);
        free(data);
        return status;
    }
    return OS_EOK;
}

void
DeviceFirmwareTreeDestroy(
    _In_ DeviceFirmwareTree_t* tree)
{
    if (tree == NULL) {
        return;
    }

    free((void*)tree->Data);
    memset(tree, 0, sizeof(DeviceFirmwareTree_t));
}
