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
 * Firmware decoding of BCM2712 (Raspberry Pi 5, Compute Module 5) pin
 * controllers and pin states. See bcm2712-pins.c. Everything here reads the
 * device tree only. No hardware is touched.
 */

#ifndef __FIRMWARE_BOARDS_BCM2712_PINS_H__
#define __FIRMWARE_BOARDS_BCM2712_PINS_H__

#include <firmware/tree/tree.h>

/**
 * @brief Check whether a node is a BCM2712 pin controller. Matches every
 * compatible of Linux's drivers/pinctrl/bcm/pinctrl-bcm2712.c, for the
 * C0 and D0 steppings and for the always-on (AON) block.
 *
 * @param node Node to check.
 * @return Nonzero for a BCM2712 pin controller.
 */
__EXTERN int
FdtBcm2712IsPinController(
    _In_ const struct FdtResources* node);

/**
 * @brief Check whether a pin state of a BCM2712 pin controller may be kept as
 * the boot firmware left it, so it needs no pin controller driver.
 *
 * That is the case for a state that only sets the pull of the dedicated
 * eMMC/SD pads ("emmc_*"). The state node itself must hold "pins" and exactly
 * one of "bias-pull-up", "bias-pull-down" or "bias-disable", and nothing
 * else apart from "phandle", "linux,phandle" and "name". bcm2712-pins.c
 * explains why such a state is safe to keep.
 *
 * @param tree Parsed tree. The caller holds a reference.
 * @param stateNode Structure offset of the pin state node.
 * @return OS_EOK when the state may be kept.
 *         OS_ENOENT when stateNode is not a node of the tree.
 *         OS_EINVALPARAMS for a malformed node, "pins" list or bias property.
 *         OS_ENOTSUPPORTED for a state that selects a function, names another
 *         pin, uses subnodes or sets anything besides the pull. Such a state
 *         needs a pin controller driver.
 */
__EXTERN oserr_t
FdtBcm2712CheckKeptPinState(
    _In_ const struct FdtTree* tree,
    _In_ uint32_t              stateNode);

#endif //!__FIRMWARE_BOARDS_BCM2712_PINS_H__
