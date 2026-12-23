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
 * The dependency plan of a platform device: the power domains, supplies,
 * clocks, resets and pin states that its firmware node and its parent
 * buses name, the I2C controller that its own node names in "ddc", and the GPIO
 * lines that its node and the nodes below it name.
 * Everything here reads the device tree only. No hardware is touched.
 */

#ifndef __FIRMWARE_DEPENDENCIES_H__
#define __FIRMWARE_DEPENDENCIES_H__

#include <firmware/tree/tree.h>

#define FDT_PLATFORM_MAX_DEPENDENCIES 32
#define FDT_PLATFORM_MAX_ARGUMENTS    4

enum FdtPlatformDependencyKind {
    FdtPlatformPower,
    FdtPlatformSupply,
    FdtPlatformClock,
    FdtPlatformReset,
    FdtPlatformPins,
    // A GPIO line that the device's driver sets or reads itself
    // (OSIOCTLREQUEST_GPIO_LINE). The entry only makes the device wait for
    // the line's GPIO controller and keeps the device a user of it while it
    // is prepared. Acquiring it changes no hardware. NodeOffset is the GPIO
    // controller, Arguments holds the line and the flags cell, Consumer is
    // the node that names the line and Property the "gpios" or "-gpios"
    // property it is named in.
    FdtPlatformGpio,
    // The I2C controller that the device's driver sends its transfers to. The
    // entry only makes the device wait for the controller's driver and keeps
    // the device a user of it while it is prepared. Acquiring it changes no
    // hardware. NodeOffset is the I2C controller, ArgumentCount is 0,
    // Consumer is the device's own node and Property is "ddc", the property
    // of an HDMI node that names the controller for reading the monitor's
    // description. The driver asks deviced for the controller with
    // OSIOCTLREQUEST_DEVICE_CONNECTIONS.
    FdtPlatformI2c
};

/**
 * @brief Device setup requirement decoded from firmware.
 * NodeOffset selects the controller driver. Arguments contains the decoded
 * binding cells, or the pin-state node for FdtPlatformPins. Fixed is set for
 * validated resources that need no runtime callback.
 *
 * Consumer is the node whose property named this requirement. It is the
 * device itself, a parent bus, or for a GPIO line a node below the device,
 * such as an Ethernet PHY.
 * Property is that property's name, for example "vmmc-supply" or "clocks",
 * or NULL for a pin state. It points into the tree or to a constant string,
 * and stays valid while the caller holds a tree reference. Drivers select their own supplies by this name and their own
 * clocks by their position in "clocks".
 */
struct FdtPlatformDependency {
    enum FdtPlatformDependencyKind Kind;
    uint32_t                       NodeOffset;
    uint32_t                       ArgumentCount;
    uint32_t                       Arguments[FDT_PLATFORM_MAX_ARGUMENTS];
    int                            Fixed;
    uint32_t                       Consumer;
    const char*                    Property;
};

/**
 * @brief Ordered device setup requirements, copied without changing hardware.
 * Process Entries from first to last during setup. Release completed requests
 * in reverse order so parent resources stay available until children are done.
 */
struct FdtPlatformDependencies {
    uint32_t                     Count;
    struct FdtPlatformDependency Entries[FDT_PLATFORM_MAX_DEPENDENCIES];
};

/**
 * @brief Decode and validate device setup dependencies from the shared inventory.
 *
 * The caller must hold a tree reference during this call. Decoding leaves
 * registers and clocks unchanged and takes no references to runtime devices.
 * "phys", "usb-phy", "phy-handle" and the assigned-clock properties get no
 * entry: the device's driver handles them or leaves them alone. Every
 * dependency node must exist and be enabled. An empty list means firmware specifies no external dependencies.
 *
 * An I2C controller comes from the "ddc" property of the device's own node,
 * which must hold one handle. Its entry comes after the pin states. A "ddc" of
 * a parent bus gives no entry, and neither does a node that names itself, as
 * the device would wait for itself.
 *
 * The GPIO lines come from the "gpios" and "-gpios" properties of the device's
 * own node and of the enabled nodes below it, down to
 * DEVICE_FIRMWARE_NODE_MAX_DEPTH levels, the nodes a driver can read
 * (FdtNodeSetVisit). They come after every other entry. A line is left out
 * when its controller is the device's node or a node below it, as the device
 * would wait for itself, and so is a "gpio-hog" node, whose "gpios" names
 * lines of its parent without a phandle. The reset line of an Ethernet PHY
 * ("phy-reset-gpios" of the MAC, "reset-gpios" of the PHY) is an entry like
 * any other line, and the MAC driver pulses it itself.
 *
 * @param tree Parsed tree with a reference held by the caller.
 * @param node Structure offset of the native device.
 * @param dependencies Receives a copy of the decoded requirements. Unchanged on failure.
 * @return OS_EOK, an invalid-reference error, or OS_ENOTSUPPORTED for a binding
 *         or capacity this interface cannot represent.
 */
oserr_t
FdtPlatformDependencies(
    _In_  const struct FdtTree*           tree,
    _In_  uint32_t                        node,
    _Out_ struct FdtPlatformDependencies* dependencies);

/**
 * @brief Decode only the device's dependencies when its bus is already prepared.
 *
 * @param tree Shared tree. The caller must hold a reference during this call.
 * @param node Child of a bus with separate runtime setup, such as RP1.
 * @param dependencies Receives a copy of the decoded requirements. Unchanged on error.
 * @return OS_EOK or a firmware validation or support error.
 */
oserr_t
FdtPlatformLocalDependencies(
    _In_  const struct FdtTree*           tree,
    _In_  uint32_t                        node,
    _Out_ struct FdtPlatformDependencies* dependencies);

/**
 * @brief Read the rate of a "fixed-clock" node. Such a clock always runs at
 * the rate its "clock-frequency" property gives, and needs no driver.
 *
 * @param node Node that a clock reference names.
 * @param rate Receives the rate in Hz on success. Unchanged on failure.
 * @return OS_EOK, OS_ENOENT when the node is not a "fixed-clock", or
 *         OS_EINVALPARAMS when "clock-frequency" is missing, malformed or zero.
 */
oserr_t
FdtFixedClockRate(
    _In_  const struct FdtNode* node,
    _Out_ uint32_t*             rate);

#endif //!__FIRMWARE_DEPENDENCIES_H__
