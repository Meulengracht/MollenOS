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
 * Decoder of the dependency plan of a platform device. See
 * firmware/bindings/dependencies.h.
 */

#include <firmware/bindings/dependencies.h>
#include <firmware/bindings/ethernet.h>
#include <firmware/bindings/gpio.h>
#include <firmware/bindings/platform.h>
#include <firmware/tree/decode-log.h>
#include <ddk/utils.h>
#include <string.h>
#include <stdio.h>

// GPIO line properties that only report a state to the device's driver, such
// as a switch the driver reads. Nothing must be set up for them before the
// driver starts, so the plan accepts them on any node once every reference
// decodes, and acquires nothing for them.
static const char* const g_platformInputLines[] = {
    "cd-gpios", // card detect switch of an SD slot (mmc-controller binding)
    "wp-gpios"  // write protect switch of an SD slot (mmc-controller binding)
};

static int
__PlatformIsInputLine(
    _In_ const char* name)
{
    for (size_t i = 0; i < sizeof(g_platformInputLines) / sizeof(g_platformInputLines[0]); i++) {
        if (!strcmp(name, g_platformInputLines[i])) {
            return 1;
        }
    }
    return 0;
}

static oserr_t
__PlatformInputLine(
    _In_ const struct FdtTree*      tree,
    _In_ const struct FdtResources* node,
    _In_ const char*                property)
{
    struct FdtGpioLine line;
    uint32_t           index = 0;
    oserr_t            status;

    // Every entry must name a usable GPIO controller, so the driver can rely
    // on the layout (handle, line, flags) when it reads the property itself.
    // The entries are read until the first index that has none.
    status = FdtGpioReference(tree, node->NodeOffset, property, index, &line);
    while (status == OS_EOK) {
        index++;
        status = FdtGpioReference(tree, node->NodeOffset, property, index, &line);
    }

    if (status != OS_ENOENT) {
        FDT_DECODE_ERROR("__PlatformInputLine: node %u property %s entry %u does not decode (%u)",
                         node->NodeOffset, property, index, status);
        return status;
    }

    // An empty property names no line at all.
    if (index == 0) {
        FDT_DECODE_ERROR("__PlatformInputLine: node %u property %s names no line", node->NodeOffset, property);
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

static int
__PlatformHasManagedProperties(
    _In_ const struct FdtNode* node)
{
    // A resource with a constant output rate may still need setup. Check for
    // properties that require runtime callbacks before treating it as fixed.
    for (size_t i = 0; i < node->PropertyCount; i++) {
        const char* name = node->Properties[i].Name;
        size_t      length = strlen(name);
        
        if (!strcmp(name, "clocks") || !strcmp(name, "resets") || !strcmp(name, "power-domains")) {
            return 1;
        }

        if (!strcmp(name, "phys") || !strcmp(name, "gpios") || !strncmp(name, "pinctrl-", 8)) {
            return 1;
        }
        
        if (!strncmp(name, "assigned-clock", 14) ||
            (length >= 7 && !strcmp(name + length - 7, "-supply")) ||
            (length >= 6 && !strcmp(name + length - 6, "-gpios"))) {
            return 1;
        }
    }
    return 0;
}

static oserr_t
__PlatformDependencyAppend(
    _InOut_ struct FdtPlatformDependencies*     plan,
    _In_    const struct FdtPlatformDependency* dependency)
{
    // Boards needing more entries exceed this build's limit. Report them as
    // unsupported, since their firmware description may still be valid.
    if (plan->Count == FDT_PLATFORM_MAX_DEPENDENCIES) {
        FDT_DECODE_ERROR("__PlatformDependencyAppend: dependency of kind %u exceeds the %u entry limit",
                         (uint32_t)dependency->Kind, (uint32_t)FDT_PLATFORM_MAX_DEPENDENCIES);
        return OS_ENOTSUPPORTED;
    }
    plan->Entries[plan->Count++] = *dependency;
    return OS_EOK;
}

// Checks a clock reference. A fixed clock must have a valid rate and no
// argument cells. It is marked Fixed when nothing else gates it, so it needs
// no owner. Returns OS_EINVALPARAMS for a bad fixed clock.
static oserr_t
__PlatformCheckClock(
    _In_    const struct FdtResources*    resource,
    _In_    uint32_t                      count,
    _InOut_ struct FdtPlatformDependency* dependency)
{
    uint32_t rate;
    oserr_t  status;

    // OS_ENOENT means the clock is not a fixed one. The rate is not
    // kept here. It only has to be valid, so a driver can read it later.
    status = FdtFixedClockRate(&resource->View, &rate);
    if (status != OS_EOK && status != OS_ENOENT) {
        FDT_DECODE_ERROR("__PlatformCheckClock: fixed-clock %u has no usable rate (%u)",
                         resource->NodeOffset, status);
        return OS_EINVALPARAMS;
    }

    if (status == OS_EOK && count != 0) {
        FDT_DECODE_ERROR("__PlatformCheckClock: fixed-clock %u is named with %u cells, expected none",
                         resource->NodeOffset, count);
        return OS_EINVALPARAMS;
    }

    // A fixed clock needs no runtime control only when it has no gates
    // or dependencies. GPIO-gated and programmable clocks need a driver.
    if (status == OS_EOK && !__PlatformHasManagedProperties(&resource->View)) {
        dependency->Fixed = 1;
    }
    return OS_EOK;
}

static oserr_t
__PlatformReferences(
    _In_    const struct FdtTree*           tree,
    _In_    const struct FdtResources*      node,
    _In_    const char*                     property,
    _In_    const char*                     cells,
    _In_    enum FdtPlatformDependencyKind  kind,
    _InOut_ struct FdtPlatformDependencies* plan)
{
    const uint8_t* bytes;
    uint32_t       length;
    uint32_t       offset = 0;

    // Each reference starts with a firmware node handle followed by argument
    // cells. The referenced node specifies their count, so entry sizes can
    // vary within the same property.
    bytes = FdtProperty(&node->View, property, &length);
    while (offset < length) {
        struct FdtPlatformDependency dependency;
        struct FdtResources          resource;
        const uint8_t*               arguments;
        uint32_t                     count;
        oserr_t                      status;
        
        status = FdtNextReference(
            tree,
            bytes,
            length,
            cells,
            0,
            &offset,
            &resource,
            &arguments
        );
        if (status != OS_EOK) {
            FDT_DECODE_ERROR("__PlatformReferences: node %u has an invalid %s entry at byte %u (%u)",
                             node->NodeOffset, property, offset, status);
            return status;
        }

        status = FdtScalar(&resource.View, cells, &count);
        if (status != OS_EOK) {
            FDT_DECODE_ERROR("__PlatformReferences: node %u %s resource %u has no %s (%u)",
                             node->NodeOffset, property, resource.NodeOffset, cells, status);
            return status;
        }

        if (count > FDT_PLATFORM_MAX_ARGUMENTS) {
            FDT_DECODE_ERROR("__PlatformReferences: node %u %s resource %u needs %u arguments, limit is %u",
                             node->NodeOffset, property, resource.NodeOffset, count,
                             (uint32_t)FDT_PLATFORM_MAX_ARGUMENTS);
            return OS_ENOTSUPPORTED;
        }

        memset(&dependency, 0, sizeof(struct FdtPlatformDependency));
        dependency.Kind = kind;
        dependency.NodeOffset = resource.NodeOffset;
        dependency.ArgumentCount = count;
        dependency.Consumer = node->NodeOffset;
        dependency.Property = property;

        // Firmware stores cells in big-endian order. Copy decoded values into
        // the plan so runtime callbacks do not need to parse firmware bytes.
        for (uint32_t i = 0; i < count; i++) {
            dependency.Arguments[i] = FdtReadBe32(arguments + 4 * i);
        }

        if (kind == FdtPlatformClock) {
            status = __PlatformCheckClock(&resource, count, &dependency);
            if (status != OS_EOK) {
                return status;
            }
        }

        status = __PlatformDependencyAppend(plan, &dependency);
        if (status != OS_EOK) {
            FDT_DECODE_ERROR("__PlatformReferences: node %u could not record %s resource %u (%u)",
                             node->NodeOffset, property, resource.NodeOffset, status);
            return status;
        }
    }
    return OS_EOK;
}

static oserr_t
__PlatformSupplies(
    _In_    const struct FdtTree*           tree,
    _In_    const struct FdtResources*      node,
    _InOut_ struct FdtPlatformDependencies* plan)
{
    struct FdtResources          resource;
    struct FdtPlatformDependency dependency = { .Kind = FdtPlatformSupply };
    oserr_t                      status;

    // Find supply properties by their -supply suffix, as in vdd-supply.
    // Each property contains one controller handle.
    for (size_t i = 0; i < node->View.PropertyCount; i++) {
        const struct FdtProperty* property = &node->View.Properties[i];
        size_t                    length = strlen(property->Name);
        
        if (length <= 7 || strcmp(property->Name + length - 7, "-supply") != 0) {
            continue;
        }
        
        // A controller handle must occupy exactly four bytes.
        if (property->Length != 4) {
            FDT_DECODE_ERROR("__PlatformSupplies: node %u property %s has length %u, expected 4",
                             node->NodeOffset, property->Name, property->Length);
            return OS_EINVALPARAMS;
        }

        status = FdtFindResources(tree, FdtReadBe32(property->Value), &resource);
        if (status != OS_EOK) {
            FDT_DECODE_ERROR("__PlatformSupplies: node %u property %s references an unknown node (%u)",
                             node->NodeOffset, property->Name, status);
            return status;
        }
        
        // Drivers name a supply by this property, so keep it with the entry.
        dependency.NodeOffset = resource.NodeOffset;
        dependency.Consumer = node->NodeOffset;
        dependency.Property = property->Name;
        status = __PlatformDependencyAppend(plan, &dependency);
        if (status != OS_EOK) {
            FDT_DECODE_ERROR("__PlatformSupplies: node %u could not record supply resource %u (%u)",
                             node->NodeOffset, resource.NodeOffset, status);
            return status;
        }
    }
    return OS_EOK;
}

oserr_t
FdtFixedClockRate(
    _In_  const struct FdtNode* node,
    _Out_ uint32_t*             rate)
{
    uint32_t frequency;
    oserr_t  status;

    if (!FdtCompatible(node, "fixed-clock")) {
        return OS_ENOENT;
    }

    status = FdtScalar(node, "clock-frequency", &frequency);
    if (status != OS_EOK) {
        FDT_DECODE_ERROR("FdtFixedClockRate: fixed-clock %u has no usable clock-frequency (%u)",
                         node->NodeOffset, status);
        return OS_EINVALPARAMS;
    }

    if (frequency == 0) {
        FDT_DECODE_ERROR("FdtFixedClockRate: fixed-clock %u has a clock-frequency of zero",
                         node->NodeOffset);
        return OS_EINVALPARAMS;
    }

    *rate = frequency;
    return OS_EOK;
}

static oserr_t
__PlatformPins(
    _In_    const struct FdtTree*           tree,
    _In_    const struct FdtResources*      node,
    _InOut_ struct FdtPlatformDependencies* plan)
{
    char           property[32];
    const uint8_t* names;
    const uint8_t* states;
    uint32_t       length;
    uint32_t       offset;
    uint32_t       defaultIndex;
    uint32_t       nameCount;
    oserr_t        status;

    // The position of "default" in pinctrl-names selects pinctrl-N.
    // Use pinctrl-0 when no names list is present.
    names = FdtProperty(&node->View, "pinctrl-names", &length);
    status = FdtNameIndex(names, length, "default", &defaultIndex, &nameCount);
    if (status != OS_EOK && status != OS_ENOENT) {
        FDT_DECODE_ERROR("__PlatformPins: node %u has a malformed pinctrl-names list (%u)",
                         node->NodeOffset, status);
        return OS_EINVALPARAMS;
    }

    if (status == OS_ENOENT) {
        // A named state list must identify the default state before setup.
        if (names != NULL) {
            FDT_DECODE_ERROR("__PlatformPins: node %u has no default pinctrl state", node->NodeOffset);
            return OS_ENOTSUPPORTED;
        }
        defaultIndex = 0;
    }

    snprintf(property, sizeof(property), "pinctrl-%u", defaultIndex);
    states = FdtProperty(&node->View, property, &length);
    if (states == NULL) {
        if (names != NULL) {
            FDT_DECODE_ERROR("__PlatformPins: node %u names a default state but has no %s",
                             node->NodeOffset, property);
            return OS_EINVALPARAMS;
        }
        return OS_EOK;
    }

    if (length & 3) {
        FDT_DECODE_ERROR("__PlatformPins: node %u property %s has length %u, expected a multiple of 4",
                         node->NodeOffset, property, length);
        return OS_EINVALPARAMS;
    }

    for (offset = 0; offset < length; offset += 4) {
        struct FdtPlatformDependency dependency;
        struct FdtResources          state;
        const struct FdtResources*   parent;
        
        status = FdtFindResources(tree, FdtReadBe32(states + offset), &state);
        if (status != OS_EOK) {
            FDT_DECODE_ERROR("__PlatformPins: node %u property %s references an unknown node at byte %u (%u)",
                             node->NodeOffset, property, offset, status);
            return status;
        }

        // Skip grouping nodes without a compatible string to find the pin
        // controller. Its driver receives the state node as an argument.
        parent = FdtTreeParent(tree, state.NodeOffset);
        while (parent != NULL && parent->Compatible == NULL) {
            parent = FdtTreeParent(tree, parent->NodeOffset);
        }

        if (parent == NULL) {
            FDT_DECODE_ERROR("__PlatformPins: node %u pin state %u has no controller",
                             node->NodeOffset, state.NodeOffset);
            return OS_ENOTSUPPORTED;
        }

        // The pinctrl-N name lives in a local buffer, so pin entries carry no
        // property name. Drivers never select pin states by name.
        memset(&dependency, 0, sizeof(struct FdtPlatformDependency));
        dependency.Kind = FdtPlatformPins;
        dependency.NodeOffset = parent->NodeOffset;
        dependency.Arguments[0] = state.NodeOffset;
        dependency.ArgumentCount = 1;
        dependency.Consumer = node->NodeOffset;
        
        status = __PlatformDependencyAppend(plan, &dependency);
        if (status != OS_EOK) {
            FDT_DECODE_ERROR("__PlatformPins: node %u could not record pin controller %u (%u)",
                             node->NodeOffset, parent->NodeOffset, status);
            return status;
        }
    }
    return OS_EOK;
}

// Refuses a node with a GPIO or PHY property that needs a driver. Reset
// lines of a validated Ethernet MAC or PHY are allowed, and input lines only
// have to decode. Returns OS_ENOTSUPPORTED for a property that needs a driver.
static oserr_t
__PlatformCheckProperties(
    _In_ const struct FdtTree*      tree,
    _In_ const struct FdtResources* resource,
    _In_ int                        ethernetPhy,
    _In_ int                        hasEthernet)
{
    oserr_t status;

    // GPIO-controlled resets, enables, and legacy PHY references require a
    // driver that understands their binding before the device can start.
    for (size_t i = 0; i < resource->View.PropertyCount; i++) {
        const char* name = resource->View.Properties[i].Name;
        size_t      nameLength = strlen(name);

        // The Ethernet parser has checked these reset descriptions. Reject
        // other GPIO uses until their setup is supported.
        if (ethernetPhy && !strcmp(name, "reset-gpios")) {
            continue;
        }

        if (hasEthernet && (!strcmp(name, "phy-handle") || !strcmp(name, "phy-reset-gpios"))) {
            continue;
        }

        // A line the driver only reads needs no setup. Its references must
        // still decode.
        if (__PlatformIsInputLine(name)) {
            status = __PlatformInputLine(tree, resource, name);
            if (status != OS_EOK) {
                return status;
            }
            continue;
        }

        if (!strcmp(name, "gpios") || !strcmp(name, "phy-handle") || !strcmp(name, "usb-phy")) {
            FDT_DECODE_ERROR("__PlatformCheckProperties: node %u property %s needs a driver",
                             resource->NodeOffset, name);
            return OS_ENOTSUPPORTED;
        }
        
        if (nameLength >= 6 && !strcmp(name + nameLength - 6, "-gpios")) {
            FDT_DECODE_ERROR("__PlatformCheckProperties: node %u property %s needs a driver",
                             resource->NodeOffset, name);
            return OS_ENOTSUPPORTED;
        }
    }
    return OS_EOK;
}

// Records the dependencies of one node in the order runtime setup uses them.
// The plan keeps the entries added before a failure.
static oserr_t
__PlatformRecordDependencies(
    _In_    const struct FdtTree*           tree,
    _In_    const struct FdtResources*      resource,
    _InOut_ struct FdtPlatformDependencies* plan)
{
    oserr_t status;

    // Record power and supplies before clocks, resets and pin settings. Runtime
    // setup follows this order, and cleanup releases the list in reverse.
    status = __PlatformReferences(
        tree,
        resource,
        "power-domains",
        "#power-domain-cells",
        FdtPlatformPower,
        plan
    );
    if (status != OS_EOK) {
        FDT_DECODE_ERROR("__PlatformRecordDependencies: node %u power domains rejected (%u)",
                         resource->NodeOffset, status);
        return status;
    }

    status = __PlatformSupplies(tree, resource, plan);
    if (status != OS_EOK) {
        FDT_DECODE_ERROR("__PlatformRecordDependencies: node %u supplies rejected (%u)",
                         resource->NodeOffset, status);
        return status;
    }

    // A board may know that the "clocks" of a node are not the node's own
    // dependencies (g_fdtPlatformBoardHooks). Its other kinds are planned.
    if (g_fdtPlatformBoardHooks.ClocksAreDependencies(&resource->View)) {
        status = __PlatformReferences(
            tree,
            resource,
            "clocks",
            "#clock-cells",
            FdtPlatformClock,
            plan
        );
        if (status != OS_EOK) {
            FDT_DECODE_ERROR("__PlatformRecordDependencies: node %u clocks rejected (%u)",
                             resource->NodeOffset, status);
            return status;
        }
    }

    status = __PlatformReferences(
        tree,
        resource,
        "resets",
        "#reset-cells",
        FdtPlatformReset,
        plan
    );
    if (status != OS_EOK) {
        FDT_DECODE_ERROR("__PlatformRecordDependencies: node %u resets rejected (%u)",
                         resource->NodeOffset, status);
        return status;
    }

    status = __PlatformPins(tree, resource, plan);
    if (status != OS_EOK) {
        FDT_DECODE_ERROR("__PlatformRecordDependencies: node %u pin control rejected (%u)",
                         resource->NodeOffset, status);
        return status;
    }

    status = __PlatformReferences(
        tree,
        resource,
        "phys",
        "#phy-cells",
        FdtPlatformPhy,
        plan
    );
    if (status != OS_EOK) {
        FDT_DECODE_ERROR("__PlatformRecordDependencies: node %u phys rejected (%u)",
                         resource->NodeOffset, status);
        return status;
    }
    return OS_EOK;
}

static oserr_t
__PlatformNodeDependencies(
    _In_    const struct FdtTree*           tree,
    _In_    const struct FdtResources*      resource,
    _InOut_ struct FdtPlatformDependencies* plan,
    _In_    int                            ethernetPhy)
{
    struct DeviceEthernetConfiguration ethernet;
    uint32_t                           length;
    oserr_t                            status;
    int                                hasEthernet = 0;

    if (resource == NULL || resource->Malformed || resource->ParentMalformed) {
        FDT_DECODE_ERROR("__PlatformNodeDependencies: node is missing or malformed");
        return OS_EINVALPARAMS;
    }
    
    if (resource->Disabled || resource->ParentDisabled) {
        TRACE("__PlatformNodeDependencies: node %u is disabled", resource->NodeOffset);
        return OS_ENOENT;
    }
    
    if (FdtProperty(&resource->View, "assigned-clocks", &length) != NULL ||
        FdtProperty(&resource->View, "assigned-clock-parents", &length) != NULL ||
        FdtProperty(&resource->View, "assigned-clock-rates", &length) != NULL) {
        FDT_DECODE_ERROR("__PlatformNodeDependencies: node %u needs assigned-clock setup",
                         resource->NodeOffset);
        return OS_ENOTSUPPORTED;
    }

    // Before accepting Ethernet properties below, validate the full MAC/PHY
    // layout, including reset and MDIO support. A phy-handle alone is insufficient.
    if (FdtProperty(&resource->View, "phy-handle", &length) != NULL) {
        status = FdtEthernetConfiguration(tree, resource->NodeOffset, &ethernet);
        if (status != OS_EOK) {
            return status;
        }
        hasEthernet = 1;
    }

    // Check every property for a binding that needs a driver, then record
    // the dependencies. The Ethernet MDIO and PHY nodes come last.
    status = __PlatformCheckProperties(tree, resource, ethernetPhy, hasEthernet);
    if (status != OS_EOK) {
        return status;
    }

    status = __PlatformRecordDependencies(tree, resource, plan);
    if (status != OS_EOK) {
        return status;
    }

    if (hasEthernet) {
        // Platform setup also handles the MDIO and PHY nodes' dependencies.
        // The MAC's Ethernet interface handles MDIO transactions and the
        // validated PHY reset line.
        if (ethernet.MdioNode != resource->NodeOffset) {
            status = __PlatformNodeDependencies(
                tree,
                FdtTreeNode(tree, ethernet.MdioNode),
                plan,
                0
            );
            if (status != OS_EOK) {
                return status;
            }
        }
        return __PlatformNodeDependencies(
            tree,
            FdtTreeNode(tree, ethernet.PhyNode),
            plan,
            1
        );
    }
    return OS_EOK;
}

oserr_t
FdtPlatformLocalDependencies(
    _In_  const struct FdtTree*           tree,
    _In_  uint32_t                        node,
    _Out_ struct FdtPlatformDependencies* dependencies)
{
    struct FdtPlatformDependencies result = { 0 };
    oserr_t                        status;

    // The parent bus must already be prepared, as it is for RP1 children.
    // Decode this device and its linked Ethernet nodes without adding bus requirements.
    status = __PlatformNodeDependencies(
        tree,
        FdtTreeNode(tree, node),
        &result,
        0
    );
    if (status == OS_EOK) {
        // Return the plan only after the full parse succeeds. Entries from a
        // failed parse would allow the caller to prepare only part of the device.
        *dependencies = result;
    }
    return status;
}

oserr_t
FdtPlatformDependencies(
    _In_  const struct FdtTree*           tree,
    _In_  uint32_t                        node,
    _Out_ struct FdtPlatformDependencies* dependencies)
{
    const struct FdtResources*     parentNodes[FDT_MAX_DEPTH];
    const struct FdtResources*     resource = FdtTreeNode(tree, node);
    struct FdtPlatformDependencies ldeps = { 0 };
    uint32_t                       count = 0;

    if (resource == NULL) {
        FDT_DECODE_ERROR("FdtPlatformDependencies: node %u does not exist", node);
        return OS_ENOENT;
    }

    // Collect this node and its parents. Walk the list backwards below to
    // process the root first.
    while (resource != NULL) {
        if (count == FDT_MAX_DEPTH) {
            FDT_DECODE_ERROR("FdtPlatformDependencies: node %u is nested deeper than %u levels",
                             node, (uint32_t)FDT_MAX_DEPTH);
            return OS_EINVALPARAMS;
        }
        parentNodes[count++] = resource;
        resource = FdtTreeParent(tree, resource->NodeOffset);
    }

    // Simple-bus parents can also require power or clocks. List their dependencies
    // first so runtime setup enables them before the child's dependencies.
    while (count) {
        oserr_t status = __PlatformNodeDependencies(tree, parentNodes[--count], &ldeps, 0);
        if (status != OS_EOK) {
            FDT_DECODE_ERROR("FdtPlatformDependencies: node %u rejected at tree depth %u (%u)",
                             node, count, status);
            return status;
        }
    }

    // Every level must succeed before the caller receives the dependency list.
    memcpy(dependencies, &ldeps, sizeof(struct FdtPlatformDependencies));
    return OS_EOK;
}
