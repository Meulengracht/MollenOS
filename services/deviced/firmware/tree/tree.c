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
 * The parsed device tree that tree.h declares: building the node records from
 * the blob, the reference count, and lookups and walks over the records.
 */

#include <ddk/utils.h>
#include <stdlib.h>
#include <string.h>

#include <firmware/tree/tree-private.h>

struct __FdtBuilder {
    struct FdtTree*  Tree;
    const uint8_t*   Structure;
    size_t           Capacity;
    size_t           ParentPath[FDT_MAX_DEPTH];
    int              Depth;
    int              CallbackFailed;
};

static oserr_t
__ReaderBegin(
    _InOut_ void*       context,
    _In_    const char* name,
    _In_    uint32_t    length)
{
    struct __FdtBuilder*  builder = context;
    struct FdtTree*       tree = builder->Tree;
    struct __FdtEntry*    entries;
    struct __FdtEntry*    entry;
    const struct FdtNode* parent;
    size_t                capacity;
    (void)length;

    if (tree->Count == builder->Capacity) {
        capacity = builder->Capacity ? builder->Capacity * 2 : 64;
        if (capacity < builder->Capacity || capacity > SIZE_MAX / sizeof(*entries)) {
            ERROR("__ReaderBegin: node %s entry capacity overflow (%u)", name, OS_EOOM);
            builder->CallbackFailed = 1;
            return OS_EOOM;
        }
        entries = realloc(tree->Entries, capacity * sizeof(*entries));
        if (entries == NULL) {
            ERROR("__ReaderBegin: node %s could not grow the entry array (%u)", name, OS_EOOM);
            builder->CallbackFailed = 1;
            return OS_EOOM;
        }
        tree->Entries = entries;
        builder->Capacity = capacity;
    }

    builder->Depth++;
    entry = &tree->Entries[tree->Count];
    
    memset(entry, 0, sizeof(struct __FdtEntry));
    entry->Depth = builder->Depth;
    entry->Parent = builder->Depth ? builder->ParentPath[builder->Depth - 1] : SIZE_MAX;
    entry->Resources.View.Name = name;
    entry->Resources.View.NodeOffset = (uint32_t)((const uint8_t*)name - builder->Structure) - 4;
    
    if (entry->Parent != SIZE_MAX) {
        parent = &tree->Entries[entry->Parent].Resources.View;
        entry->Resources.View.ParentDisabled = parent->Disabled || parent->ParentDisabled;
        entry->Resources.View.ParentMalformed = parent->Malformed || parent->ParentMalformed;
    }

    builder->ParentPath[builder->Depth] = tree->Count++;
    return OS_EOK;
}

static oserr_t
__ReaderProperty(
    _InOut_ void*       context,
    _In_    const char* name,
    _In_    const void* value,
    _In_    uint32_t    length)
{
    struct __FdtBuilder* builder = context;
    struct __FdtEntry*   entry = &builder->Tree->Entries[builder->ParentPath[builder->Depth]];
    struct FdtNode*      node = &entry->Resources.View;
    struct FdtProperty*  properties;
    const uint8_t*       bytes = value;

    // Duplicate names would leave the cached value dependent on property order.
    for (size_t i = 0; i < node->PropertyCount; i++) {
        if (!strcmp(node->Properties[i].Name, name)) {
            ERROR("__ReaderProperty: node %u has duplicate property %s (%u)",
                  node->NodeOffset, name, OS_EINVALPARAMS);
            builder->CallbackFailed = 1;
            return OS_EINVALPARAMS;
        }
    }

    if (node->PropertyCount >= SIZE_MAX / sizeof(*properties) - 1) {
        ERROR("__ReaderProperty: node %u property %s exceeds the property array limit (%u)",
              node->NodeOffset, name, OS_EOOM);
        builder->CallbackFailed = 1;
        return OS_EOOM;
    }

    properties = realloc(
        (void*)node->Properties,
        (node->PropertyCount + 1) * sizeof(*properties)
    );
    if (properties == NULL) {
        ERROR("__ReaderProperty: node %u could not allocate property %s (%u)",
              node->NodeOffset, name, OS_EOOM);
        builder->CallbackFailed = 1;
        return OS_EOOM;
    }
    
    node->Properties = properties;
    properties[node->PropertyCount++] = (struct FdtProperty) { name, bytes, length };
    
    if (!strcmp(name, "compatible") || !strcmp(name, "status")) {
        uint32_t offset = 0;
        
        if (!length) {
            WARNING("__ReaderProperty: node %u has an empty %s property",
                    node->NodeOffset, name);
            node->Malformed = 1;
        }

        while (offset < length) {
            const uint8_t* end = memchr(bytes + offset, 0, length - offset);
            if (end == NULL || end == bytes + offset) {
                WARNING("__ReaderProperty: node %u property %s has an invalid string at byte %u",
                        node->NodeOffset, name, offset);
                node->Malformed = 1;
                break;
            }

            offset = (uint32_t)(end - bytes) + 1;
            if (!strcmp(name, "status") && offset != length) {
                WARNING("__ReaderProperty: node %u status has extra data at byte %u",
                        node->NodeOffset, offset);
                node->Malformed = 1;
            }
        }

        if (!strcmp(name, "status")) {
            node->Disabled = !((length == 3 && !memcmp(bytes, "ok", 3)) ||
                (length == 5 && !memcmp(bytes, "okay", 5)));
            if (node->Disabled) {
                TRACE("__ReaderProperty: node %u is disabled by status", node->NodeOffset);
            }
        }
    } else if (!strcmp(name, "phandle") || !strcmp(name, "linux,phandle")) {
        if (length != 4) {
            WARNING("__ReaderProperty: node %u property %s has length %u, expected 4",
                    node->NodeOffset, name, length);
            node->Malformed = 1;
        } else {
            uint32_t phandle = FdtReadBe32(bytes);
            if (!phandle || phandle == UINT32_MAX ||
                (node->Phandle && node->Phandle != phandle)) {
                WARNING("__ReaderProperty: node %u property %s has invalid or conflicting phandle %u",
                        node->NodeOffset, name, phandle);
                node->Malformed |= 1;
            }
            node->Phandle = phandle;
        }
    }
    return OS_EOK;
}

static oserr_t
__ReaderEnd(
    _InOut_ void* context)
{
    struct __FdtBuilder* builder = context;

    // The subtree ends immediately before the next node appended to the array.
    builder->Tree->Entries[builder->ParentPath[builder->Depth]].End = builder->Tree->Count;
    builder->Depth--;
    return OS_EOK;
}

static int
__CompareNodes(
    _In_ const void* left,
    _In_ const void* right)
{
    const struct __FdtEntry* a = *(const struct __FdtEntry* const*)left;
    const struct __FdtEntry* b = *(const struct __FdtEntry* const*)right;

    return (a->Resources.Phandle > b->Resources.Phandle) -
        (a->Resources.Phandle < b->Resources.Phandle);
}

static size_t
__FindOffset(
    _In_ const struct FdtTree* tree,
    _In_ uint32_t              offset)
{
    size_t low = 0;
    size_t high = tree->Count;
    size_t middle;

    while (low < high) {
        middle = low + (high - low) / 2;
        
        if (tree->Entries[middle].Resources.NodeOffset < offset) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }

    if (low == tree->Count || tree->Entries[low].Resources.NodeOffset != offset) {
        return SIZE_MAX;
    }
    return low;
}

static const struct FdtResources*
__FindPath(
    _In_ const struct FdtTree* tree,
    _In_ const char*           path,
    _In_ size_t                length)
{
    size_t parent = 0;
    size_t position = 1;

    if (!length || path[0] != '/') {
        WARNING("__FindPath: path length %u is empty or not absolute", (uint32_t)length);
        return NULL;
    }

    while (position < length) {
        size_t end = position;
        size_t match;
        
        while (end < length && path[end] != '/') {
            end++;
        }
        match = SIZE_MAX;

        // End skips each child's subtree so only direct children are compared.
        for (size_t child = parent + 1; child < tree->Entries[parent].End;
             child = tree->Entries[child].End) {
            const char* name = tree->Entries[child].Resources.Name;
            
            if (strlen(name) == end - position && !memcmp(name, path + position, end - position)) {
                if (match != SIZE_MAX) {
                    WARNING("__FindPath: parent node %u has duplicate child name %s",
                            tree->Entries[parent].Resources.NodeOffset, name);
                    return NULL;
                }
                match = child;
            }
        }

        if (match == SIZE_MAX) {
            return NULL;
        }
        
        parent = match;
        position = end + 1;
    }
    return &tree->Entries[parent].Resources;
}

static void
__ResolveConsole(
    _InOut_ struct FdtTree* tree)
{
    const struct FdtResources* chosen = __FindPath(tree, "/chosen", 7);
    const struct FdtResources* aliases;
    const struct FdtResources* console;
    const struct FdtProperty*  property;
    const uint8_t*             path;
    uint32_t                   length;
    size_t                     nameLength;
    size_t                     i;

    if (chosen == NULL || chosen->Malformed || chosen->Disabled) {
        TRACE("__ResolveConsole: /chosen is absent, malformed or disabled");
        return;
    }

    path = FdtProperty(&chosen->View, "stdout-path", &length);
    if (path == NULL || !length) {
        TRACE("__ResolveConsole: node %u has no stdout-path", chosen->NodeOffset);
        return;
    }

    if (path[length - 1] || strlen((const char*)path) != length - 1) {
        WARNING("__ResolveConsole: node %u has a malformed stdout-path of length %u",
                chosen->NodeOffset, length);
        return;
    }

    // A colon separates the node path or alias from console options.
    nameLength = strcspn((const char*)path, ":");
    if (path[0] != '/') {
        aliases = __FindPath(tree, "/aliases", 8);
        
        if (aliases == NULL || aliases->Malformed || aliases->Disabled) {
            WARNING("__ResolveConsole: node %u stdout-path %s needs an available /aliases node",
                    chosen->NodeOffset, (const char*)path);
            return;
        }
        
        for (i = 0; i < aliases->View.PropertyCount; i++) {
            property = &aliases->View.Properties[i];
            if (strlen(property->Name) == nameLength && !memcmp(property->Name, path, nameLength)) {
                break;
            }
        }
        
        if (i == aliases->View.PropertyCount) {
            WARNING("__ResolveConsole: aliases node %u has no entry for stdout-path %s",
                    aliases->NodeOffset, (const char*)path);
            return;
        }

        path = property->Value;
        length = property->Length;
        if (!length || path[length - 1] || strlen((const char*)path) != length - 1) {
            WARNING("__ResolveConsole: aliases node %u property %s has invalid path length %u",
                    aliases->NodeOffset, property->Name, length);
            return;
        }
        
        nameLength = strcspn((const char*)path, ":");
    }

    console = __FindPath(tree, (const char*)path, nameLength);
    if (console == NULL) {
        WARNING("__ResolveConsole: node %u stdout-path %s could not be resolved",
                chosen->NodeOffset, (const char*)path);
        return;
    }
    
    if (console->Disabled || console->ParentDisabled) {
        TRACE("__ResolveConsole: console node %u or its parent is disabled", console->NodeOffset);
        return;
    }
    
    if (console->Malformed || console->ParentMalformed) {
        WARNING("__ResolveConsole: console node %u or its parent is malformed", console->NodeOffset);
        return;
    }
    tree->Console = console;
}

oserr_t
FdtTreeCreate(
    _In_  const void*      blob,
    _In_  size_t           length,
    _Out_ struct FdtTree** treeOut)
{
    struct FDTHeader     header;
    struct FdtTree*      tree;
    struct FdtResources* parentPath;
    struct __FdtEntry*   entry;
    oserr_t              status;
    size_t               i;
    
    struct __FdtBuilder  builder = { 
        .Depth = -1
    };
    struct FdtParser     parser = { 
        __ReaderBegin,
        __ReaderProperty,
        __ReaderEnd,
        &builder
    };
    
    status = FdtParseHeader(
        blob,
        length > UINT32_MAX ? UINT32_MAX : (uint32_t)length,
        &header
    );
    if (status != OS_EOK) {
        ERROR("FdtTreeCreate: could not parse the header of a %llu-byte blob (%u)",
              (unsigned long long)length, status);
        return status;
    }

    tree = calloc(1, sizeof(struct FdtTree));
    if (tree == NULL) {
        ERROR("FdtTreeCreate: could not allocate the tree (%u)", OS_EOOM);
        return OS_EOOM;
    }
    
    atomic_init(&tree->References, 1);
    builder.Tree = tree;
    builder.Structure = (const uint8_t*)blob + header.OffDtStruct;
    
    status = FdtParseStructure(
        builder.Structure,
        header.SizeDtStruct,
        (const char*)blob + header.OffDtStrings,
        header.SizeDtStrings,
        &parser
    );
    if (status != OS_EOK) {
        if (!builder.CallbackFailed) {
            ERROR("FdtTreeCreate: could not parse structure at offset %u, length %u (%u)",
                  header.OffDtStruct, header.SizeDtStruct, status);
        }
        FdtTreeRelease(tree);
        return status;
    }

    // The parser visits parents first, so their decoded records are available
    // when a child needs inherited address and interrupt settings.
    parentPath = malloc(FDT_MAX_DEPTH * sizeof(*parentPath));
    tree->PhandleIndex = malloc(tree->Count * sizeof(struct __FdtEntry*));
    if (parentPath == NULL) {
        ERROR("FdtTreeCreate: could not allocate the parent path (%u)", OS_EOOM);
        free(parentPath);
        FdtTreeRelease(tree);
        return OS_EOOM;
    }

    if (tree->PhandleIndex == NULL) {
        ERROR("FdtTreeCreate: could not allocate the phandle index for %llu nodes (%u)",
              (unsigned long long)tree->Count, OS_EOOM);
        free(parentPath);
        FdtTreeRelease(tree);
        return OS_EOOM;
    }
    
    for (i = 0; i < tree->Count; i++) {
        entry = &tree->Entries[i];
        FdtDecodeResources(&entry->Resources.View, parentPath, entry->Depth);
        entry->Resources = parentPath[entry->Depth];
        if (entry->Resources.Phandle) {
            tree->PhandleIndex[tree->PhandleCount++] = entry;
        }
    }
    free(parentPath);
    
    qsort(
        tree->PhandleIndex,
        tree->PhandleCount,
        sizeof(*tree->PhandleIndex),
        __CompareNodes
    );
    __ResolveConsole(tree);
    
    *treeOut = tree;
    return OS_EOK;
}

void
FdtTreeAddReference(
    _In_ struct FdtTree* tree)
{
    atomic_fetch_add(&tree->References, 1);
}

unsigned int
FdtTreeGetReferenceCount(
    _In_ struct FdtTree* tree)
{
    return atomic_load(&tree->References);
}

void
FdtTreeRelease(
    _In_ struct FdtTree* tree)
{
    if (tree == NULL || atomic_fetch_sub(&tree->References, 1) != 1) {
        return;
    }
    
    for (size_t i = 0; i < tree->Count; i++) {
        free((void*)tree->Entries[i].Resources.View.Properties);
    }
    
    free(tree->PhandleIndex);
    free(tree->Entries);
    free(tree);
}

const struct FdtResources*
FdtTreeNode(
    _In_ const struct FdtTree* tree,
    _In_ uint32_t              offset)
{
    size_t index = __FindOffset(tree, offset);

    if (index == SIZE_MAX) {
        WARNING("FdtTreeNode: node offset %u was not found", offset);
        return NULL;
    }
    return &tree->Entries[index].Resources;
}

const struct FdtResources*
FdtTreeConsole(
    _In_ const struct FdtTree* tree)
{
    return tree->Console;
}

const struct FdtResources*
FdtTreeFindPath(
    _In_ const struct FdtTree* tree,
    _In_ const char*           path,
    _In_ size_t                length)
{
    return __FindPath(tree, path, length);
}

const struct FdtResources*
FdtTreeParent(
    _In_ const struct FdtTree* tree,
    _In_ uint32_t             offset)
{
    size_t index = __FindOffset(tree, offset);

    if (index == SIZE_MAX) {
        WARNING("FdtTreeParent: node offset %u was not found", offset);
        return NULL;
    }

    if (tree->Entries[index].Parent == SIZE_MAX) {
        return NULL;
    }
    return &tree->Entries[tree->Entries[index].Parent].Resources;
}

oserr_t
FdtVisitSubtree(
    _In_    const struct FdtTree* tree,
    _In_    uint32_t              offset,
    _In_    FdtResourceFn         visitor,
    _InOut_ void*                 context)
{
    struct FdtResources* parentPath;
    size_t               index = __FindOffset(tree, offset);
    size_t               parent;
    size_t               end;

    if (index == SIZE_MAX) {
        WARNING("FdtVisitSubtree: node offset %u was not found (%u)", offset, OS_ENOENT);
        return OS_ENOENT;
    }

    parentPath = malloc(FDT_MAX_DEPTH * sizeof(struct FdtResources));
    if (parentPath == NULL) {
        ERROR("FdtVisitSubtree: node %u could not allocate the parent path (%u)", offset, OS_EOOM);
        return OS_EOOM;
    }
    
    parent = tree->Entries[index].Parent;
    while (parent != SIZE_MAX) {
        parentPath[tree->Entries[parent].Depth] = tree->Entries[parent].Resources;
        parent = tree->Entries[parent].Parent;
    }
    
    end = tree->Entries[index].End;
    for (; index < end; index++) {
        parentPath[tree->Entries[index].Depth] = tree->Entries[index].Resources;
        visitor(parentPath, tree->Entries[index].Depth, context);
    }
    
    free(parentPath);
    return OS_EOK;
}
