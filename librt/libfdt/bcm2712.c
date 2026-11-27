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

#include "bcm2712.h"
#include <fdt/reader.h>

// CPU address window of the BCM2712 peripheral bus (/soc@107c000000). Its
// "ranges" property maps bus addresses 0x0-0x7fffffff to CPU addresses
// 0x10_0000_0000-0x10_7fff_ffff. A device whose first register block lies
// inside this window sits on that bus.
#define __BCM2712_SOC_CPU_BASE   0x1000000000ULL
#define __BCM2712_SOC_CPU_LENGTH 0x80000000ULL

// Highest bus address (inclusive) that devices on the peripheral bus can use:
// 32-bit masters, as Linux gives them a 32-bit DMA mask.
#define __BCM2712_SOC_DMA_LIMIT        0xFFFFFFFFULL

// Highest bus address (inclusive) that the VideoCore mailbox can hand to the
// firmware, the first 1 GiB of RAM. The VideoCore takes 30-bit addresses:
// bits 31:30 of an address select one of its cache aliases (0x40000000,
// 0x80000000, 0xc0000000), so a buffer at or above 1 GiB lands somewhere else
// in RAM.
#define __BCM2712_VIDEOCORE_DMA_LIMIT  0x3FFFFFFFULL

oserr_t
FdtDmaBcm2712Soc(
    _In_  const FdtDmaBoardPath_t* path,
    _Out_ FdtDmaBusWindows_t*      windows)
{
    uint64_t offset;
    uint64_t limit;

    if (path == NULL || windows == NULL) {
        return OS_EINVALPARAMS;
    }

    // The route belongs to the SoC, so every board built on BCM2712 gets it:
    // the Raspberry Pi 5, the Compute Module 5 and the others. The board name
    // in the root compatible is not checked. The SoC name is, so a tree of
    // another SoC with a bus at the same address is still refused.
    if (!FdtStringListContains(path->RootCompatible, path->RootCompatibleLength, "brcm,bcm2712")) {
        return OS_ENOTSUPPORTED;
    }

    // The peripheral bus is a simple-bus with one address and one size cell.
    if (path->BusAddressCells != 1 || path->BusSizeCells != 1 ||
        !FdtStringListContains(path->BusCompatible, path->BusCompatibleLength, "simple-bus")) {
        return OS_ENOTSUPPORTED;
    }

    // The whole first register block must sit inside the bus window. The
    // subtraction cannot wrap once the base is known to be inside it.
    if (path->RegisterLength == 0 ||
        path->RegisterBase < __BCM2712_SOC_CPU_BASE ||
        path->RegisterBase - __BCM2712_SOC_CPU_BASE >= __BCM2712_SOC_CPU_LENGTH) {
        return OS_ENOTSUPPORTED;
    }
    offset = path->RegisterBase - __BCM2712_SOC_CPU_BASE;
    if (path->RegisterLength > __BCM2712_SOC_CPU_LENGTH - offset) {
        return OS_ENOTSUPPORTED;
    }

    // Devices on this bus put CPU physical addresses on the bus unchanged
    // (no 0xc0000000 alias as on BCM2711) and reach RAM below 4 GiB. The
    // VideoCore mailbox is the exception: the firmware behind it only reaches
    // the first 1 GiB. That limit belongs to the VideoCore, so other devices
    // such as SDIO1 keep the 4 GiB route and need no bounce buffers.
    limit = __BCM2712_SOC_DMA_LIMIT;
    if (FdtStringListContains(path->DeviceCompatible, path->DeviceCompatibleLength, "brcm,bcm2835-mbox")) {
        limit = __BCM2712_VIDEOCORE_DMA_LIMIT;
    }

    *windows = (FdtDmaBusWindows_t) {
        .State = FdtDmaPropertyIdentity,
        .ChildLimit = limit
    };
    return OS_EOK;
}
