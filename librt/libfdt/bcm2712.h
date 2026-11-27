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
 * Broadcom BCM2712 board DMA fallback rules
 */

#ifndef __FDT_BCM2712_H__
#define __FDT_BCM2712_H__

#include <fdt/board.h>

/**
 * @brief Check whether a path describes a device on the BCM2712 peripheral
 *        bus and return its direct DMA route.
 *
 * BCM2712 trees (Raspberry Pi 5, Compute Module 5 and others) describe the
 * peripheral bus as /soc@107c000000, a "simple-bus" with one address and one
 * size cell and the CPU window 0x10_0000_0000-0x10_7fff_ffff. The bus has no
 * dma-ranges property, both in the upstream Linux tree and in the Raspberry
 * Pi tree. The hardware still gives its devices direct DMA: they put CPU
 * physical addresses on the bus unchanged and reach RAM below 4 GiB, as
 * Linux gives them a 32-bit DMA mask. The VideoCore mailbox (message buffers
 * for the firmware) and SDIO1 sit on this bus.
 *
 * The mailbox only gets the first 1 GiB. The VideoCore reads bits 31:30 of
 * an address as a cache alias, so it cannot reach RAM at or above 1 GiB.
 * Older Raspberry Pi trees (rpi-6.6.y) said so with dma-ranges =
 * <0xc0000000 0x0 0x0 0x40000000> ("Emulate a contiguous 30-bit address
 * range for DMA"). Current trees drop that and keep Linux's CMA, which backs
 * every coherent DMA buffer, inside the first 1 GiB instead (alloc-ranges =
 * <0x0 0x0 0x0 0x40000000>). Linux then hands the mailbox physical addresses
 * below 1 GiB. The mailbox is told apart by its "brcm,bcm2835-mbox"
 * compatible.
 *
 * A path matches when the root compatible names "brcm,bcm2712" (the board
 * name is not checked), the bus is a "simple-bus" with one address and one
 * size cell, and the device's first register block lies fully inside the
 * CPU window above. The device compatible only selects the limit. Callers
 * must have already verified the three-level layout (root -> bus -> device)
 * and checked that the bus has no dma-ranges property. Call through
 * FdtDmaBoardRoute. Output is unchanged if the path does not match.
 *
 * @param path    Root, bus, and device details for the candidate path.
 * @param windows Receives a pass-through window on match: 1 GiB for the
 *                VideoCore mailbox, 4 GiB for every other device.
 * @return OS_EOK for a device on the BCM2712 peripheral bus, OS_ENOTSUPPORTED
 *         for any other bus or SoC, or OS_EINVALPARAMS for NULL pointers.
 */
__EXTERN oserr_t
FdtDmaBcm2712Soc(
    _In_  const FdtDmaBoardPath_t* path,
    _Out_ FdtDmaBusWindows_t*      windows);

#endif //!__FDT_BCM2712_H__
