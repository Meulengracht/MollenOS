/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * The node and property accessors that reader.h declares. They read the node
 * records of a parsed tree and need nothing of the tree's inner layout.
 */

#include <ddk/utils.h>
#include <string.h>

#include <firmware/tree/reader.h>
#include <firmware/tree/resources.h>

struct __FdtNodeVisitor {
    FdtNodeFn Visitor;
    void*     Context;
};

const uint8_t*
FdtProperty(
    _In_  const struct FdtNode* node,
    _In_  const char*           name,
    _Out_ uint32_t*             length)
{
    for (size_t i = 0; i < node->PropertyCount; i++) {
        if (!strcmp(node->Properties[i].Name, name)) {
            *length = node->Properties[i].Length;
            return node->Properties[i].Value;
        }
    }
    
    *length = 0;
    return NULL;
}

int
FdtCompatible(
    _In_ const struct FdtNode* node,
    _In_ const char*           compatible)
{
    uint32_t       length;
    const uint8_t* value = FdtProperty(node, "compatible", &length);
    uint32_t       offset = 0;

    if (node->Malformed) {
        return 0;
    }

    while (offset < length) {
        const uint8_t* end = memchr(value + offset, 0, length - offset);
        if (end == NULL) {
            WARNING("FdtCompatible: node %u has an unterminated compatible entry at byte %u",
                    node->NodeOffset, offset);
            return 0;
        }

        if (!strcmp((const char*)value + offset, compatible)) {
            return 1;
        }
        offset = (uint32_t)(end - value) + 1;
    }
    return 0;
}

oserr_t
FdtScalar(
    _In_  const struct FdtNode* node,
    _In_  const char*           name,
    _Out_ uint32_t*             value)
{
    uint32_t       length;
    const uint8_t* property;

    property = FdtProperty(node, name, &length);
    if (property == NULL) {
        TRACE("FdtScalar: node %u has no property %s (%u)", node->NodeOffset, name, OS_ENOENT);
        return OS_ENOENT;
    }

    if (length != 4) {
        ERROR("FdtScalar: node %u property %s has length %u, expected 4",
            node->NodeOffset, name, length);
        return OS_EINVALPARAMS;
    }

    *value = FdtReadBe32(property);
    return OS_EOK;
}

oserr_t
FdtFindNode(
    _In_  const struct FdtTree* tree,
    _In_  uint32_t              phandle,
    _Out_ struct FdtNode*       node)
{
    struct FdtResources resources;
    oserr_t             status;

    if (node == NULL) {
        ERROR("FdtFindNode: phandle %u has no output node (%u)", phandle, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    status = FdtFindResources(tree, phandle, &resources);
    if (status != OS_EOK) {
        return status;
    }

    *node = resources.View;
    return status;
}

static void
__VisitNodeViews(
    _In_    const struct FdtResources* resources,
    _In_    int                        depth,
    _InOut_ void*                      context)
{
    struct __FdtNodeVisitor* visitor = context;
    struct FdtNode           nodes[FDT_MAX_DEPTH];

    for (int i = 0; i <= depth; i++) {
        nodes[i] = resources[i].View;
    }
    visitor->Visitor(nodes, depth, visitor->Context);
}

oserr_t
FdtWalkNodes(
    _In_    const struct FdtTree* tree,
    _In_    FdtNodeFn             visitor,
    _InOut_ void*                 context)
{
    struct __FdtNodeVisitor adapter = { visitor, context };
    if (visitor == NULL) {
        return OS_EOK;
    }
    return FdtWalkResources(tree, __VisitNodeViews, &adapter);
}
