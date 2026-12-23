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
 * Firmware decoding for the GPIO, clock, reset, power domain, pin and I2C
 * controllers behind a controller's device, and for the client node through
 * which a device reaches the platform firmware. Only standard bindings are
 * used: "mboxes", "gpio-controller", "#clock-cells", "#reset-cells" and
 * "#power-domain-cells". Board knowledge comes from the controller
 * compatibles and clock routes of the driver manifest, which the caller
 * passes in.
 */

#include <firmware/bindings/controllers.h>
#include <firmware/bindings/gpio.h>
#include <ddk/utils.h>
#include <firmware/tree/decode-log.h>
#include <string.h>

/**
 * @brief Search state for the client nodes of one device and their children.
 *
 * A client node is an enabled node whose "mboxes" property names the device.
 * The search visits every node of the tree. Clients collects the client
 * nodes, so the second pass can look at their direct children.
 * Status is the error of a device with too many client nodes, since the tree
 * visitor cannot return one. A node whose "mboxes" does not decode sets no
 * error: it is left out, and the search goes on.
 */
struct __ControllerClients {
    const struct FdtTree* Tree;
    uint32_t              Device;
    uint32_t              Count;
    uint32_t              Clients[FDT_CONTROLLER_MAX_CLIENTS];
    oserr_t               Status;
};

/**
 * @brief Search state for the direct children of the client nodes that carry
 * one property, such as "gpio-controller" or "#clock-cells".
 * Rules may limit the children to some compatibles. Node is the last match
 * and Count the number of matches.
 */
struct __ControllerChild {
    const struct __ControllerClients* Clients;
    const struct FdtControllerRules*  Rules;
    const char*                       Property;
    uint32_t                          Node;
    uint32_t                          Count;
};

/**
 * @brief Search state for the node that one clock route applies to.
 * Node is the last enabled match with one clock cell, and Count the number of
 * such matches.
 */
struct __ControllerRouteNode {
    const char* Compatible;
    uint32_t    Node;
    uint32_t    Count;
};

// Checks a clock, reset or power domain controller node. cellsProperty is
// "#clock-cells", "#reset-cells" or "#power-domain-cells", and the node must
// have it with the value 1.
static oserr_t
__ControllerOneCellNode(
    _In_ const struct FdtResources* node,
    _In_ const char*                cellsProperty)
{
    uint32_t cells;
    oserr_t  status;

    if (node->Malformed || node->ParentMalformed) {
        ERROR("__ControllerOneCellNode: node %u is malformed", node->NodeOffset);
        return OS_EINVALPARAMS;
    }

    status = FdtScalar(&node->View, cellsProperty, &cells);
    if (status != OS_EOK) {
        ERROR("__ControllerOneCellNode: node %u has a missing or malformed %s (%u)",
              node->NodeOffset, cellsProperty, status);
        return OS_EINVALPARAMS;
    }

    // One cell selects a clock, a reset line or a power domain of the
    // controller. That number goes to the driver unchanged.
    if (cells != 1) {
        ERROR("__ControllerOneCellNode: node %u has %s %u, only 1 is supported",
              node->NodeOffset, cellsProperty, cells);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

static void
__FindClients(
    _In_    const struct FdtResources* nodes,
    _In_    int                        depth,
    _InOut_ void*                      context)
{
    struct __ControllerClients* search = context;
    const struct FdtResources*  node = &nodes[depth];
    struct FdtResources         mailbox;
    const uint8_t*              mboxes;
    const uint8_t*              arguments;
    uint32_t                    length;
    uint32_t                    offset = 0;
    oserr_t                     status;

    if (search->Status != OS_EOK || node->Disabled || node->ParentDisabled) {
        return;
    }

    // "mboxes" lists mailbox handles, each followed by "#mbox-cells" cells.
    // The node is a client of the device if any entry names it.
    mboxes = FdtProperty(&node->View, "mboxes", &length);
    while (mboxes != NULL && offset < length) {
        // The line below reports a bad entry, so the decoder stays quiet.
        FdtDecodeQuietBegin();
        status = FdtNextReference(
            search->Tree,
            mboxes,
            length,
            "#mbox-cells",
            0,
            &offset,
            &mailbox,
            &arguments
        );
        FdtDecodeQuietEnd();
        if (status != OS_EOK) {
            // Only this node is wrong, or its mailbox is disabled (OS_ENOENT).
            // The size of the entry is unknown then, so the entries after it
            // cannot be read either. The search goes on with the next node.
            ERROR("__FindClients: node %s (%u) is skipped, its mboxes entry at byte %u names no usable mailbox (%u)",
                  node->Name, node->NodeOffset, offset, status);
            return;
        }

        if (mailbox.NodeOffset != search->Device) {
            continue;
        }

        if (search->Count == FDT_CONTROLLER_MAX_CLIENTS) {
            ERROR("__FindClients: node %u has more than %u client nodes",
                  search->Device, (uint32_t)FDT_CONTROLLER_MAX_CLIENTS);
            search->Status = OS_ENOTSUPPORTED;
            return;
        }
        search->Clients[search->Count++] = node->NodeOffset;
        return;
    }
}

// Tells whether the client nodes of a device are needed to find the kinds
// that were asked for: for the way to the firmware, and for a controller
// whose property the device's own node does not have. The pin and I2C
// controllers are always the device's own node.
static int
__NeedsClients(
    _In_ const struct FdtResources* device,
    _In_ uint32_t                   kinds)
{
    uint32_t length;

    if (kinds & DEVICE_CONTROLLER_FIRMWARE) {
        return 1;
    }

    if ((kinds & DEVICE_CONTROLLER_GPIO) &&
        FdtProperty(&device->View, "gpio-controller", &length) == NULL) {
        return 1;
    }

    if ((kinds & DEVICE_CONTROLLER_CLOCK) &&
        FdtProperty(&device->View, "#clock-cells", &length) == NULL) {
        return 1;
    }

    if ((kinds & DEVICE_CONTROLLER_RESET) &&
        FdtProperty(&device->View, "#reset-cells", &length) == NULL) {
        return 1;
    }

    return (kinds & DEVICE_CONTROLLER_POWER_DOMAIN) &&
           FdtProperty(&device->View, "#power-domain-cells", &length) == NULL;
}

static int
__IsClient(
    _In_ const struct __ControllerClients* clients,
    _In_ uint32_t                          node)
{
    for (uint32_t i = 0; i < clients->Count; i++) {
        if (clients->Clients[i] == node) {
            return 1;
        }
    }
    return 0;
}

static int
__AllowedChild(
    _In_ const struct FdtResources*       node,
    _In_ const struct FdtControllerRules* rules)
{
    if (rules == NULL || rules->CompatibleCount == 0) {
        return 1;
    }

    for (uint32_t i = 0; i < rules->CompatibleCount; i++) {
        if (FdtCompatible(&node->View, rules->Compatibles[i])) {
            return 1;
        }
    }
    return 0;
}

static void
__FindChild(
    _In_    const struct FdtResources* nodes,
    _In_    int                        depth,
    _InOut_ void*                      context)
{
    struct __ControllerChild*  search = context;
    const struct FdtResources* node = &nodes[depth];
    uint32_t                   length;

    // The tree walk reaches every node. Only direct children of a client
    // node count.
    if (depth == 0 || !__IsClient(search->Clients, nodes[depth - 1].NodeOffset)) {
        return;
    }

    if (node->Disabled || FdtProperty(&node->View, search->Property, &length) == NULL) {
        return;
    }

    // A child that the manifest does not name belongs to another driver.
    if (!__AllowedChild(node, search->Rules)) {
        return;
    }

    search->Node = node->NodeOffset;
    search->Count++;
}

static oserr_t
__FindClientChild(
    _In_     const struct FdtTree*             tree,
    _In_     const struct __ControllerClients* clients,
    _In_Opt_ const struct FdtControllerRules*  rules,
    _In_     const char*                       property,
    _Out_    uint32_t*                         child)
{
    struct __ControllerChild search = {
        .Clients = clients,
        .Rules = rules,
        .Property = property,
        .Node = FDT_CONTROLLER_NONE
    };
    oserr_t status;

    *child = FDT_CONTROLLER_NONE;
    if (clients->Count == 0) {
        return OS_EOK;
    }

    status = FdtWalkResources(tree, __FindChild, &search);
    if (status != OS_EOK) {
        ERROR("__FindClientChild: the tree could not be walked for %s (%u)", property, status);
        return status;
    }

    // Two enabled children of the same kind would control the same numbers
    // twice, and nothing says which one the device stands for.
    if (search.Count > 1) {
        ERROR("__FindClientChild: %u enabled children of client nodes have %s",
              search.Count, property);
        return OS_ENOTSUPPORTED;
    }

    *child = search.Node;
    return OS_EOK;
}

static void
__FindRouteNode(
    _In_    const struct FdtResources* nodes,
    _In_    int                        depth,
    _InOut_ void*                      context)
{
    struct __ControllerRouteNode* search = context;
    const struct FdtResources*    node = &nodes[depth];
    uint32_t                      cells;

    if (node->Disabled || node->ParentDisabled || node->Malformed || node->ParentMalformed) {
        return;
    }

    if (!FdtCompatible(&node->View, search->Compatible)) {
        return;
    }

    // Consumers select a clock of the node with one cell. With any other
    // count, the clock numbers of the route do not apply.
    if (FdtScalar(&node->View, "#clock-cells", &cells) != OS_EOK || cells != 1) {
        WARNING("__FindRouteNode: node %u (%s) has no single #clock-cells, its clock route is skipped",
                node->NodeOffset, search->Compatible);
        return;
    }

    search->Node = node->NodeOffset;
    search->Count++;
}

static oserr_t
__ResolveRoutes(
    _In_    const struct FdtTree*           tree,
    _In_    uint32_t                        device,
    _In_    const struct FdtClockRouteRule* rules,
    _In_    uint32_t                        ruleCount,
    _InOut_ struct FdtControllerNodes*      nodes)
{
    oserr_t status;

    for (uint32_t i = 0; i < ruleCount; i++) {
        struct __ControllerRouteNode search = {
            .Compatible = rules[i].Compatible,
            .Node = FDT_CONTROLLER_NONE
        };

        status = FdtWalkResources(tree, __FindRouteNode, &search);
        if (status != OS_EOK) {
            ERROR("__ResolveRoutes: node %u could not walk the tree for %s (%u)",
                  device, rules[i].Compatible, status);
            return status;
        }

        // A route for hardware this board does not have is not an error. The
        // same driver manifest serves several boards.
        if (search.Count == 0) {
            TRACE("__ResolveRoutes: node %u has no enabled %s node, route skipped",
                  device, rules[i].Compatible);
            continue;
        }

        // The route names a clock by compatible only. With two such nodes,
        // nothing says which one the driver controls.
        if (search.Count > 1) {
            ERROR("__ResolveRoutes: node %u clock route matches %u enabled %s nodes",
                  device, search.Count, rules[i].Compatible);
            return OS_ENOTSUPPORTED;
        }

        nodes->Routes[nodes->RouteCount++] = (struct FdtClockRoute) {
            .Node = search.Node,
            .SourceClock = rules[i].SourceClock,
            .ControllerClock = rules[i].ControllerClock
        };
    }
    return OS_EOK;
}

static oserr_t
__CheckRules(
    _In_     uint32_t                         node,
    _In_Opt_ const struct FdtControllerRules* rules)
{
    if (rules == NULL) {
        return OS_EOK;
    }

    if ((rules->Compatibles == NULL && rules->CompatibleCount != 0) ||
        (rules->Routes == NULL && rules->RouteCount != 0)) {
        ERROR("__CheckRules: node %u has rule counts without lists", node);
        return OS_EINVALPARAMS;
    }

    if (rules->CompatibleCount > FDT_CONTROLLER_MAX_COMPATIBLES || rules->RouteCount > FDT_CONTROLLER_MAX_ROUTES) {
        ERROR("__CheckRules: node %u has %u compatibles and %u clock routes, the limits are %u and %u",
              node, rules->CompatibleCount, rules->RouteCount,
              (uint32_t)FDT_CONTROLLER_MAX_COMPATIBLES, (uint32_t)FDT_CONTROLLER_MAX_ROUTES);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

// Finds the GPIO controller node of a device: the device itself when it is
// a GPIO controller, otherwise a child of one of its client nodes. The node
// must be usable as a GPIO controller. result->GpioNode may be set on failure.
static oserr_t
__FindGpioNode(
    _In_     const struct FdtTree*             tree,
    _In_     uint32_t                          node,
    _In_     const struct FdtResources*        device,
    _In_     const struct __ControllerClients* clients,
    _In_Opt_ const struct FdtControllerRules*  rules,
    _InOut_  struct FdtControllerNodes*        result)
{
    uint32_t length;
    uint32_t cells;
    oserr_t  status;

    // A device that is its own GPIO controller controls its own lines. A
    // child of a client node is used only for a device without that property.
    if (FdtProperty(&device->View, "gpio-controller", &length) != NULL) {
        result->GpioNode = node;
    } else {
        status = __FindClientChild(tree, clients, rules, "gpio-controller", &result->GpioNode);
        if (status != OS_EOK) {
            ERROR("__FindGpioNode: node %u GPIO controller lookup failed (%u)", node, status);
            return status;
        }
    }

    // A device without GPIO lines is a normal answer, for example the
    // firmware mailbox of a Compute Module 5, whose tree has no GPIO expander.
    // The caller decides whether it matters.
    if (result->GpioNode == FDT_CONTROLLER_NONE) {
        TRACE("__FindGpioNode: node %u has no GPIO controller behind it", node);
        return OS_ENOENT;
    }

    status = FdtGpioControllerCheck(FdtTreeNode(tree, result->GpioNode), &cells);
    if (status != OS_EOK) {
        ERROR("__FindGpioNode: node %u GPIO controller %u is unusable (%u)",
              node, result->GpioNode, status);
        return status;
    }
    return OS_EOK;
}

// Finds the clock, reset or power domain controller node of a device by the
// same rule as for GPIO: the device's own node when it has cellsProperty,
// otherwise the child of a client node that has it. cellsProperty is
// "#clock-cells", "#reset-cells" or "#power-domain-cells". The node found must use one cell. found is
// FDT_CONTROLLER_NONE when no node has the property, and may be set on
// failure.
static oserr_t
__FindOneCellNode(
    _In_     const struct FdtTree*             tree,
    _In_     uint32_t                          node,
    _In_     const struct FdtResources*        device,
    _In_     const struct __ControllerClients* clients,
    _In_Opt_ const struct FdtControllerRules*  rules,
    _In_     const char*                       cellsProperty,
    _Out_    uint32_t*                         found)
{
    uint32_t length;
    oserr_t  status;

    if (FdtProperty(&device->View, cellsProperty, &length) != NULL) {
        *found = node;
    } else {
        status = __FindClientChild(tree, clients, rules, cellsProperty, found);
        if (status != OS_EOK) {
            ERROR("__FindOneCellNode: node %u lookup of a child with %s failed (%u)",
                  node, cellsProperty, status);
            return status;
        }
    }

    if (*found != FDT_CONTROLLER_NONE) {
        status = __ControllerOneCellNode(FdtTreeNode(tree, *found), cellsProperty);
        if (status != OS_EOK) {
            ERROR("__FindOneCellNode: node %u controller %u is unusable (%u)",
                  node, *found, status);
            return status;
        }
    }
    return OS_EOK;
}

// Finds the clock controller node of a device (__FindOneCellNode), and
// resolves the clock routes of the driver manifest. A device needs a clock
// node or a route. result may be partly filled on failure.
static oserr_t
__FindClockNodes(
    _In_     const struct FdtTree*             tree,
    _In_     uint32_t                          node,
    _In_     const struct FdtResources*        device,
    _In_     const struct __ControllerClients* clients,
    _In_Opt_ const struct FdtControllerRules*  rules,
    _InOut_  struct FdtControllerNodes*        result)
{
    oserr_t status;

    status = __FindOneCellNode(tree, node, device, clients, rules, "#clock-cells", &result->ClockNode);
    if (status != OS_EOK) {
        ERROR("__FindClockNodes: node %u clock controller lookup failed (%u)", node, status);
        return status;
    }

    status = __ResolveRoutes(
        tree,
        node,
        rules != NULL ? rules->Routes : NULL,
        rules != NULL ? rules->RouteCount : 0,
        result
    );
    if (status != OS_EOK) {
        ERROR("__FindClockNodes: node %u clock routes failed (%u)", node, status);
        return status;
    }

    if (result->ClockNode == FDT_CONTROLLER_NONE && result->RouteCount == 0) {
        WARNING("__FindClockNodes: node %u has no clock controller behind it", node);
        return OS_ENOENT;
    }
    return OS_EOK;
}

// Finds the reset controller node of a device (__FindOneCellNode). Reset
// lines have no routes, so a device needs the node itself.
static oserr_t
__FindResetNode(
    _In_     const struct FdtTree*             tree,
    _In_     uint32_t                          node,
    _In_     const struct FdtResources*        device,
    _In_     const struct __ControllerClients* clients,
    _In_Opt_ const struct FdtControllerRules*  rules,
    _InOut_  struct FdtControllerNodes*        result)
{
    oserr_t status;

    status = __FindOneCellNode(tree, node, device, clients, rules, "#reset-cells", &result->ResetNode);
    if (status != OS_EOK) {
        ERROR("__FindResetNode: node %u reset controller lookup failed (%u)", node, status);
        return status;
    }

    if (result->ResetNode == FDT_CONTROLLER_NONE) {
        WARNING("__FindResetNode: node %u has no reset controller behind it", node);
        return OS_ENOENT;
    }
    return OS_EOK;
}

// Finds the power domain controller node of a device (__FindOneCellNode).
// Power domains have no routes, so a device needs the node itself.
static oserr_t
__FindPowerDomainNode(
    _In_     const struct FdtTree*             tree,
    _In_     uint32_t                          node,
    _In_     const struct FdtResources*        device,
    _In_     const struct __ControllerClients* clients,
    _In_Opt_ const struct FdtControllerRules*  rules,
    _InOut_  struct FdtControllerNodes*        result)
{
    oserr_t status;

    status = __FindOneCellNode(tree, node, device, clients, rules, "#power-domain-cells",
                               &result->PowerDomainNode);
    if (status != OS_EOK) {
        ERROR("__FindPowerDomainNode: node %u power domain controller lookup failed (%u)", node, status);
        return status;
    }

    if (result->PowerDomainNode == FDT_CONTROLLER_NONE) {
        WARNING("__FindPowerDomainNode: node %u has no power domain controller behind it", node);
        return OS_ENOENT;
    }
    return OS_EOK;
}

// A device reaches the platform firmware through a client node: on a
// Raspberry Pi the firmware node names the mailbox in "mboxes". Which client
// node it is does not matter here, as the driver of the device talks to the
// firmware on its own. Nothing is recorded in the result.
static oserr_t
__FindFirmwareClient(
    _In_ uint32_t                          node,
    _In_ const struct __ControllerClients* clients)
{
    if (clients->Count == 0) {
        WARNING("__FindFirmwareClient: node %u has no client node, so no firmware behind it", node);
        return OS_ENOENT;
    }
    return OS_EOK;
}

struct __ControllerPinsSearch {
    uint32_t Node;
    int      HasChild;
};

static void
__FindPinsChild(
    _In_    const struct FdtResources* nodes,
    _In_    int                        depth,
    _InOut_ void*                      context)
{
    struct __ControllerPinsSearch* search = context;

    if (nodes[depth].NodeOffset != search->Node) {
        search->HasChild = 1;
    }
}

static oserr_t
__FindPinsNode(
    _In_    const struct FdtTree*       tree,
    _In_    uint32_t                    node,
    _InOut_ struct FdtControllerNodes*  result)
{
    struct __ControllerPinsSearch search = {
        .Node = node,
        .HasChild = 0
    };
    oserr_t status;

    status = FdtVisitSubtree(tree, node, __FindPinsChild, &search);
    if (status != OS_EOK) {
        ERROR("__FindPinsNode: node %u subtree could not be walked (%u)", node, status);
        return status;
    }

    if (!search.HasChild) {
        TRACE("__FindPinsNode: node %u has no child pin-state nodes", node);
        return OS_ENOENT;
    }

    result->PinsNode = node;
    return OS_EOK;
}

oserr_t
FdtFindControllerNodes(
    _In_     const struct FdtTree*            tree,
    _In_     uint32_t                         node,
    _In_     uint32_t                         kinds,
    _In_Opt_ const struct FdtControllerRules* rules,
    _Out_    struct FdtControllerNodes*       nodes)
{
    const struct FdtResources* device = FdtTreeNode(tree, node);
    struct FdtControllerNodes  result = {
        .GpioNode = FDT_CONTROLLER_NONE,
        .ClockNode = FDT_CONTROLLER_NONE,
        .ResetNode = FDT_CONTROLLER_NONE,
        .PowerDomainNode = FDT_CONTROLLER_NONE,
        .PinsNode = FDT_CONTROLLER_NONE,
        .I2cNode = FDT_CONTROLLER_NONE
    };
    struct __ControllerClients clients = {
        .Tree = tree,
        .Device = node,
        .Status = OS_EOK
    };
    oserr_t                    status;

    if (kinds == 0 || (kinds & ~(DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_CLOCK | DEVICE_CONTROLLER_FIRMWARE |
                                 DEVICE_CONTROLLER_I2C | DEVICE_CONTROLLER_PINS | DEVICE_CONTROLLER_RESET |
                                 DEVICE_CONTROLLER_POWER_DOMAIN)) != 0) {
        ERROR("FdtFindControllerNodes: node %u has an invalid kinds mask 0x%x", node, kinds);
        return OS_EINVALPARAMS;
    }

    status = __CheckRules(node, rules);
    if (status != OS_EOK) {
        return status;
    }

    if (device == NULL || device->Malformed || device->ParentMalformed) {
        ERROR("FdtFindControllerNodes: node %u is missing or malformed", node);
        return OS_EINVALPARAMS;
    }

    if (device->Disabled || device->ParentDisabled) {
        TRACE("FdtFindControllerNodes: node %u is disabled", node);
        return OS_ENOENT;
    }

    // Find the client nodes first. A controller that is not the device
    // itself is reached through one of them, and only through the device
    // their "mboxes" names. A device that is every controller it was asked
    // for needs none, so the "mboxes" of other nodes do not matter to it.
    if (__NeedsClients(device, kinds)) {
        status = FdtWalkResources(tree, __FindClients, &clients);
        if (status != OS_EOK) {
            ERROR("FdtFindControllerNodes: node %u could not walk the tree (%u)", node, status);
            return status;
        }

        if (clients.Status != OS_EOK) {
            ERROR("FdtFindControllerNodes: node %u client nodes cannot be used (%u)", node, clients.Status);
            return clients.Status;
        }
    }

    // The GPIO controller first, then the clock controller and its routes,
    // then the way to the firmware, the pin controller, the reset controller,
    // the power domain controller and the I2C controller.
    if (kinds & DEVICE_CONTROLLER_GPIO) {
        status = __FindGpioNode(tree, node, device, &clients, rules, &result);
        if (status != OS_EOK) {
            return status;
        }
    }

    if (kinds & DEVICE_CONTROLLER_CLOCK) {
        status = __FindClockNodes(tree, node, device, &clients, rules, &result);
        if (status != OS_EOK) {
            return status;
        }
    }

    if (kinds & DEVICE_CONTROLLER_FIRMWARE) {
        status = __FindFirmwareClient(node, &clients);
        if (status != OS_EOK) {
            return status;
        }
    }

    if (kinds & DEVICE_CONTROLLER_PINS) {
        status = __FindPinsNode(tree, node, &result);
        if (status != OS_EOK) {
            return status;
        }
    }

    if (kinds & DEVICE_CONTROLLER_RESET) {
        status = __FindResetNode(tree, node, device, &clients, rules, &result);
        if (status != OS_EOK) {
            return status;
        }
    }

    if (kinds & DEVICE_CONTROLLER_POWER_DOMAIN) {
        status = __FindPowerDomainNode(tree, node, device, &clients, rules, &result);
        if (status != OS_EOK) {
            return status;
        }
    }

    // The device is the I2C controller itself. No property of the node says
    // so in every tree (see the header), so there is nothing to look up.
    if (kinds & DEVICE_CONTROLLER_I2C) {
        result.I2cNode = node;
    }

    *nodes = result;
    return OS_EOK;
}
