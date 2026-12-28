/**
 * Copyright, Philip Meulengracht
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

#ifndef __VALI_ARM64_BOARD_H__
#define __VALI_ARM64_BOARD_H__

#include <arch/mmu.h>
#include <os/osdefs.h>
#include <vboot/vboot.h>

/**
 * Where the board implementation placed the uncached DMA device pool.
 * Arm64DevicePoolNotPlaced stays set until selection succeeds.
 */
enum Arm64DevicePoolPlacement {
    Arm64DevicePoolNotPlaced,
    Arm64DevicePoolDeviceTree,
    Arm64DevicePoolBelow2GiB,
    Arm64DevicePoolBelow4GiB,
    Arm64DevicePoolLowestRam
};

/**
 * @brief Run early board setup on the boot CPU during ArchPlatformInitialize.
 *
 * Called before firmware tables or the device tree are parsed. The generic board
 * takes no action here. Raspberry Pi builds with VALI_RPI5_EARLY_SERIAL
 * publish the build-configured RP1 UART0 address so serial output starts early.
 */
__EXTERN void
Arm64BoardEarlyInitialize(void);

/**
 * @brief Initialize board-specific interrupt controllers after the GIC.
 *
 * The selected board implementation may publish additional controllers.
 * The generic implementation sets up GICv3 ITS units when present.
 *
 * @param gicId          Firmware identifier of the GIC (MADT GIC ID or device
 *                       tree phandle).
 * @param interruptCount Number of usable interrupt IDs exposed by the GIC.
 * @return OS_EOK or an error that prevents interrupt initialization.
 */
__EXTERN oserr_t
Arm64BoardInterruptInitialize(
    _In_ uint32_t gicId,
    _In_ uint32_t interruptCount);

/**
 * @brief Locate and reserve the physical DMA device pool for the active board.
 *
 * Runs on the boot CPU before the MMU, heap, locks, or logging are up.
 * The generic board tries below 2 GiB, below 4 GiB, and then the lowest free
 * RAM entry with a 16 MiB default pool. The Raspberry Pi board scans the Device
 * Tree DMA routes with the pool sizes of the board: 184 MiB on a Raspberry Pi 4,
 * or 48 MiB when no free region holds 184 MiB, and 24 MiB on a Raspberry Pi 5.
 *
 * A pool the boot loader marked in the memory map (VBootMemoryType_DevicePool)
 * keeps its own length when it fits the board's placement rules. On error,
 * reasonOut receives a constant diagnostic string and nodeOut receives the
 * offending Device Tree node name (or "").
 *
 * @param boot         Validated boot information holding the memory map and DTB range.
 * @param alignment    Required power-of-two alignment for pool base and length.
 * @param poolOut      Receives the selected pool range on success.
 * @param placementOut Receives where the pool was placed (Arm64DevicePoolNotPlaced on failure).
 * @param reasonOut    Receives a human-readable failure reason on error.
 * @param nodeOut      Receives the failing node name (or "") on error.
 * @return OS_EOK on success, or an error status if no usable pool fits.
 */
__EXTERN oserr_t
Arm64BoardFindDevicePool(
    _In_    const struct VBoot*            boot,
    _In_    size_t                         alignment,
    _InOut_ PlatformDevicePool_t*          poolOut,
    _Out_   enum Arm64DevicePoolPlacement* placementOut,
    _Out_   const char**                   reasonOut,
    _Out_   const char**                   nodeOut);

#endif //!__VALI_ARM64_BOARD_H__
