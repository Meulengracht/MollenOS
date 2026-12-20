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
 */

#ifndef __FIRMWARE_PLATFORM_H__
#define __FIRMWARE_PLATFORM_H__

#include <firmware/tree/resources.h>
#include <ddk/devices/platform.h>

/**
 * @brief What deviced knows about a board's tree that the tree does not say
 * itself: a register range that is given too short (used by platform.c), and
 * a node whose "clocks" are not its own dependencies (used by
 * dependencies.c). The decoders name no vendor, so a fact about one board's
 * tree is reached through this table. firmware/boards/bcm.c holds the
 * Broadcom one, and firmware/boards/none.c one that knows nothing. Neither
 * rule touches a register.
 */
struct FdtPlatformBoardHooks {
    /**
     * @brief The length a named register range must have at least, when the
     * tree gives it too short. The decoder grows a shorter range to this
     * length, within the 4 KiB page in which the tree's range ends, and never
     * moves its base. No register is read for this.
     *
     * @param node      Node whose "compatible" names should be checked.
     * @param rangeName Entry of "reg-names" for the range.
     * @return The minimum length in bytes, or 0 when the board knows nothing
     *         about this range.
     */
    uint64_t (*MinimumRangeLength)(
        _In_ const struct FdtNode* node,
        _In_ const char*           rangeName);

    /**
     * @brief Whether the "clocks" property of a node lists dependencies of
     * the node itself. When it does not, the dependency plan of the node
     * leaves its clocks out. Its power domains, supplies, resets and pin
     * states are planned as before.
     *
     * @param node Node whose "compatible" names should be checked.
     * @return Nonzero when the clocks are the node's own dependencies, which
     *         is the answer for every node the board knows nothing about.
     */
    int (*ClocksAreDependencies)(
        _In_ const struct FdtNode* node);
};

// The tree knowledge of the boards this service supports.
// Defined in firmware/boards/bcm.c, or firmware/boards/none.c without them.
extern const struct FdtPlatformBoardHooks g_fdtPlatformBoardHooks;

/**
 * @brief Describe one enabled native platform node using its cached parent path.
 * Validates the compatible strings, complete register ranges and interrupt
 * references. Register addresses are translated to CPU physical addresses.
 * Supported GIC SPI descriptions include their controller phandle and use GIC
 * INTIDs as source numbers. Broadcom L2 interrupt controllers (brcm,l2-intc)
 * keep their controller phandle, 0..31 bit index and trigger mode. The kernel
 * rejects line resolution until that controller is registered.
 * Simple buses carry identity only, since their ranges describe their children.
 *
 * @param tree Shared tree used to look up interrupt controllers by phandle.
 * @param nodes Cached records from the root through the current node, supplied
 *              by firmware traversal. Must contain at least depth + 1 records.
 * @param depth Index of the node in nodes. Must be greater than zero.
 * @param device Receives a self-contained description on success, unchanged on
 *               failure. Registry identity, name ownership and Pending are left
 *               unset for the caller to supply when publishing the device.
 * @return OS_EOK, OS_ENOENT for a disabled/unidentified node or an interrupt
 *         controller phandle that no node has, OS_ENOTSUPPORTED for
 *         unsupported bindings, descriptor capacity or an interrupt
 *         controller that is disabled, or OS_EINVALPARAMS for malformed
 *         firmware. The caller leaves out a node that is not supported and
 *         keeps the rest of the tree.
 */
__EXTERN oserr_t
FdtDescribePlatformDevice(
    _In_  const struct FdtTree*      tree,
    _In_  const struct FdtResources* nodes,
    _In_  int                        depth,
    _Out_ PlatformDevice_t*          device);

#endif
