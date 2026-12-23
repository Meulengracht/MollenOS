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
 * controllers behind a controller's device, and for its way to the platform
 * firmware. Everything here reads the
 * device tree only. No hardware is touched.
 */

#ifndef __FIRMWARE_CONTROLLERS_H__
#define __FIRMWARE_CONTROLLERS_H__

#include <firmware/tree/tree.h>
#include <ddk/devices/controller.h>

// Marks a node field that names no node.
#define FDT_CONTROLLER_NONE       UINT32_MAX

// Clock routes that one controller's device can carry.
#define FDT_CONTROLLER_MAX_ROUTES  4

// Client nodes ("mboxes" users) that one controller's device can have.
#define FDT_CONTROLLER_MAX_CLIENTS     4

// Controller compatibles one controller's device can be limited to.
#define FDT_CONTROLLER_MAX_COMPATIBLES 4

/**
 * @brief A clock route as the driver manifest declares it ("clock-routes").
 * Consumers name the clock as cell SourceClock of the enabled node whose
 * compatible list holds Compatible. The controller driver controls the same
 * clock under the number ControllerClock.
 */
struct FdtClockRouteRule {
    const char* Compatible;
    uint32_t    SourceClock;
    uint32_t    ControllerClock;
};

/**
 * @brief What the driver manifest says about the controller nodes behind a
 * device ("controller-compatibles" and "clock-routes").
 *
 * Compatibles holds CompatibleCount strings. When there are any, a child of
 * a client node counts only when its compatible list holds one of them. This
 * tells the driver's controller nodes apart from other children of the same
 * client node, such as a second GPIO controller that another driver serves.
 * Routes holds RouteCount clock routes. Every pointer must stay valid during
 * FdtFindControllerNodes.
 */
struct FdtControllerRules {
    const char* const*              Compatibles;
    uint32_t                        CompatibleCount;
    const struct FdtClockRouteRule* Routes;
    uint32_t                        RouteCount;
};

/**
 * @brief A clock that consumers name through one controller node while another
 * controller driver controls it under a different number.
 * Node and SourceClock are what a consumer's "clocks" entry contains.
 * ControllerClock is the number deviced passes to the controller driver.
 */
struct FdtClockRoute {
    uint32_t Node;
    uint32_t SourceClock;
    uint32_t ControllerClock;
};

/**
 * @brief The firmware controller nodes that one controller's device stands behind.
 * GpioNode is a validated "gpio-controller" with "#gpio-cells" equal to 2, or
 * FDT_CONTROLLER_NONE. ClockNode is a node with "#clock-cells" equal to 1, or
 * FDT_CONTROLLER_NONE. Its clock cells are passed to the driver unchanged.
 * ResetNode is a node with "#reset-cells" equal to 1, or FDT_CONTROLLER_NONE.
 * Its reset cells are passed to the driver unchanged as line numbers.
 * PowerDomainNode is a node with "#power-domain-cells" equal to 1, or
 * FDT_CONTROLLER_NONE. Its cells are passed to the driver unchanged as
 * domain numbers.
 * PinsNode is the device's own node when it has child pin-state nodes, or
 * FDT_CONTROLLER_NONE.
 * I2cNode is the device's own node when the I2C kind was asked for, or
 * FDT_CONTROLLER_NONE.
 * Routes lists the resolved clock routes of the driver manifest: clocks of
 * other nodes that the same controller driver controls.
 */
struct FdtControllerNodes {
    uint32_t             GpioNode;
    uint32_t             ClockNode;
    uint32_t             ResetNode;
    uint32_t             PowerDomainNode;
    uint32_t             PinsNode;
    uint32_t             I2cNode;
    uint32_t             RouteCount;
    struct FdtClockRoute Routes[FDT_CONTROLLER_MAX_ROUTES];
};

/**
 * @brief Find the GPIO, clock, reset, power domain, pin and I2C controllers
 * that sit behind a device, and check that the platform firmware sits behind
 * it.
 *
 * A client node is an enabled node whose "mboxes" property names the device.
 * The tree is searched for client nodes only when a kind needs them. A node
 * whose "mboxes" has an entry that does not decode, or that names a disabled
 * mailbox, is left out with one error line, unless an earlier entry names
 * the device. The search goes on with the other nodes.
 * A candidate child is an enabled direct child of a client node. When the
 * rules list compatibles, a candidate child must also hold one of them.
 * GPIO: the device's own node when it has a "gpio-controller" property.
 * Otherwise the candidate child that has "gpio-controller".
 * Clock: the device's own node when it has a "#clock-cells" property.
 * Otherwise the candidate child that has "#clock-cells". Then every clock
 * route is resolved: a route applies to the one enabled node with its
 * compatible and "#clock-cells" equal to 1. A route whose compatible matches
 * no such node is skipped.
 * Reset: the device's own node when it has a "#reset-cells" property.
 * Otherwise the candidate child that has "#reset-cells". There are no reset
 * routes.
 * Power domain: the same rule with "#power-domain-cells".
 * Pins: the device's own node when it has child nodes.
 * I2C: always the device's own node. No property is checked, because none is
 * set in every tree: of the two HDMI I2C controllers, the Raspberry Pi 5 trees
 * give theirs "#address-cells" and the Raspberry Pi 4 trees do not. Which
 * device is an I2C controller is known from its driver, which matched the
 * node's compatible.
 * Firmware: the device has at least one client node. No node is recorded.
 *
 * The caller must hold a tree reference during this call.
 *
 * @param tree Parsed firmware tree.
 * @param node Node offset of the controller's device.
 * @param kinds Any mix of DEVICE_CONTROLLER_GPIO, DEVICE_CONTROLLER_CLOCK,
 *              DEVICE_CONTROLLER_FIRMWARE, DEVICE_CONTROLLER_I2C,
 *              DEVICE_CONTROLLER_PINS, DEVICE_CONTROLLER_RESET and
 *              DEVICE_CONTROLLER_POWER_DOMAIN.
 *              Only the requested kinds are decoded.
 * @param rules Controller rules from the manifest of the device's driver, or
 *              NULL for none. Routes are used only for DEVICE_CONTROLLER_CLOCK.
 * @param nodes Receives the nodes on success. Unchanged on failure.
 * @return OS_EOK when every requested kind found a controller.
 *         OS_ENOENT when a requested kind has no enabled controller, or the
 *         device has no client node for DEVICE_CONTROLLER_FIRMWARE.
 *         OS_EINVALPARAMS for a missing or malformed node or property, or
 *         rules whose lists are missing.
 *         OS_ENOTSUPPORTED for a binding deviced cannot use, such as a
 *         "#gpio-cells" value other than 2, a "#clock-cells",
 *         "#reset-cells" or "#power-domain-cells" value other than 1, two candidate children with the
 *         same property, two enabled nodes for one route, or more than
 *         FDT_CONTROLLER_MAX_ROUTES routes or FDT_CONTROLLER_MAX_COMPATIBLES
 *         compatibles.
 */
__EXTERN oserr_t
FdtFindControllerNodes(
    _In_     const struct FdtTree*            tree,
    _In_     uint32_t                         node,
    _In_     uint32_t                         kinds,
    _In_Opt_ const struct FdtControllerRules* rules,
    _Out_    struct FdtControllerNodes*       nodes);

#endif //!__FIRMWARE_CONTROLLERS_H__
