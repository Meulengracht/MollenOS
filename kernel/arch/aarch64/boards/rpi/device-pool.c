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
 * Device pool size of the Raspberry Pi platform. Generic ARM64 builds use
 * boards/generic/device-pool.c instead. Each board has a list of pool sizes.
 * They are tried in order, and the first one that fits a free RAM region wins.
 */

#include <arm64/board.h>
#include <arm64/boot-memory.h>
#include <arm64/memory.h>
#include <arm64/device-pool-fdt.h>
#include <debug.h>
#include <fdt/reader.h>
#include <string.h>
#include "device-pool.h"

// Pool sizes in whole 2 MiB ARM64_BLOCK_SIZE blocks:
// - Raspberry Pi 4 (BCM2711) has no IOMMU in front of the scaler, so display
//   scanbuffers must come from physically contiguous memory in this pool:
//   16 MiB for other drivers (including the 4 MiB V3D page table), five
//   3840x2160 32-bit images (about 158.2 MiB) and one 1920x1080 32-bit image
//   (about 7.9 MiB), rounded up to 184 MiB. Five is the four images of a
//   window, and the picture of the window before it that is still on the
//   screen. The smaller image is the console of the system log, which is kept
//   while a window is on the screen.
// - A Raspberry Pi 4 without a free region of that size takes 48 MiB: the
//   same 16 MiB plus three 1920x1080 32-bit images (about 23.7 MiB), rounded
//   up. A window of 3840x2160 images does not fit in it.
// - Raspberry Pi 5 / CM5 (BCM2712) routes display scanbuffers through iommu4
//   from scattered system RAM, so the pool only needs 24 MiB: 16 MiB base
//   (including the 4 MiB V3D page table), 4 MiB for iommu4 page tables, and
//   4 MiB headroom.
// The pool is placed where every direct DMA route of the device tree reaches
// it, which is below 1 GiB on the Pi 4.
#define __RPI4_DEVICE_POOL_SIZE       0xB800000U
#define __RPI4_DEVICE_POOL_SMALL_SIZE 0x3000000U
#define __RPI5_DEVICE_POOL_SIZE       0x1800000U

_Static_assert(
    __RPI4_DEVICE_POOL_SIZE != 0 && (__RPI4_DEVICE_POOL_SIZE % ARM64_BLOCK_SIZE) == 0,
    "Raspberry Pi 4 device pool size must be a nonzero multiple of ARM64_BLOCK_SIZE"
);
_Static_assert(
    __RPI4_DEVICE_POOL_SMALL_SIZE != 0 && (__RPI4_DEVICE_POOL_SMALL_SIZE % ARM64_BLOCK_SIZE) == 0,
    "Raspberry Pi 4 small device pool size must be a nonzero multiple of ARM64_BLOCK_SIZE"
);
_Static_assert(
    __RPI5_DEVICE_POOL_SIZE != 0 && (__RPI5_DEVICE_POOL_SIZE % ARM64_BLOCK_SIZE) == 0,
    "Raspberry Pi 5 device pool size must be a nonzero multiple of ARM64_BLOCK_SIZE"
);

// The sizes to try for each board, the preferred one first.
static const size_t g_rpi4PoolSizes[] = { __RPI4_DEVICE_POOL_SIZE, __RPI4_DEVICE_POOL_SMALL_SIZE };
static const size_t g_rpi5PoolSizes[] = { __RPI5_DEVICE_POOL_SIZE };

// A preferred size that no free RAM region could hold, and the size that was
// used in its place. Logging is not up when the pool is chosen, so the pair is
// kept until RpiDevicePoolReport runs. Both are zero when the preferred size
// was used, or when the board has no pool.
static size_t g_missedPoolSize;
static size_t g_smallerPoolSize;

struct __BoardMatch {
    int  Depth;
    bool IsBcm2712;
};

static oserr_t
__BoardBeginNode(
    _In_ void*       userData,
    _In_ const char* name,
    _In_ uint32_t    nameLength)
{
    struct __BoardMatch* match = userData;

    (void)name;
    (void)nameLength;
    match->Depth++;
    return OS_EOK;
}

static oserr_t
__BoardProperty(
    _In_ void*       userData,
    _In_ const char* name,
    _In_ const void* value,
    _In_ uint32_t    valueLength)
{
    struct __BoardMatch* match = userData;

    if (match->Depth == 0 && strcmp(name, "compatible") == 0) {
        if (FdtStringListContains(value, valueLength, "brcm,bcm2712")) {
            match->IsBcm2712 = true;
        }
    }
    return OS_EOK;
}

static oserr_t
__BoardEndNode(
    _In_ void* userData)
{
    struct __BoardMatch* match = userData;

    match->Depth--;
    return OS_EOK;
}

// Tells whether the device tree names a BCM2712 board. A tree that cannot be
// read counts as a Raspberry Pi 4. The scan for the DMA routes then reports
// what is wrong with the tree.
static bool
__IsBcm2712(
    _In_ const struct VBoot* boot)
{
    const uint8_t*      bytes;
    struct FDTHeader    header;
    struct __BoardMatch match = { .Depth = -1, .IsBcm2712 = false };
    struct FdtParser    parser = {
        .BeginNode = __BoardBeginNode,
        .Property = __BoardProperty,
        .EndNode = __BoardEndNode,
        .UserData = &match
    };
    oserr_t             status;

    if (boot == NULL || boot->DeviceTree.PhysicalBase == 0 ||
        boot->DeviceTree.Length < sizeof(struct FDTHeader) ||
        !Arm64BootMemoryRangeIsFirmware(
            boot,
            boot->DeviceTree.PhysicalBase,
            boot->DeviceTree.Length,
            ARM64_BOOT_IDENTITY_LIMIT)) {
        return false;
    }

    bytes = (const uint8_t*)(uintptr_t)boot->DeviceTree.PhysicalBase;
    status = FdtParseHeader(bytes, boot->DeviceTree.Length, &header);
    if (status != OS_EOK) {
        return false;
    }

    status = FdtParseStructure(
        bytes + header.OffDtStruct,
        header.SizeDtStruct,
        (const char*)bytes + header.OffDtStrings,
        header.SizeDtStrings,
        &parser
    );
    if (status != OS_EOK) {
        return false;
    }

    return match.IsBcm2712;
}

oserr_t
Arm64BoardFindDevicePool(
    _In_    const struct VBoot*            boot,
    _In_    size_t                         alignment,
    _InOut_ PlatformDevicePool_t*          poolOut,
    _Out_   enum Arm64DevicePoolPlacement* placementOut,
    _Out_   const char**                   reasonOut,
    _Out_   const char**                   nodeOut)
{
    const size_t* sizes = g_rpi4PoolSizes;
    size_t        count = sizeof(g_rpi4PoolSizes) / sizeof(g_rpi4PoolSizes[0]);
    oserr_t       status = OS_ENOENT;

    if (__IsBcm2712(boot)) {
        sizes = g_rpi5PoolSizes;
        count = sizeof(g_rpi5PoolSizes) / sizeof(g_rpi5PoolSizes[0]);
    }

    g_missedPoolSize = 0;
    g_smallerPoolSize = 0;
    *placementOut = Arm64DevicePoolNotPlaced;

    // Only a missing region (OS_ENOENT) is a reason to try the next size. Any
    // other error comes from the device tree and is the same for every size.
    // DMA routes that share no RAM give OS_ENOENT as well, and then every size
    // fails in the same way. A pool that the loader marked is taken by the
    // first try, whatever its length is.
    for (size_t i = 0; i < count; i++) {
        status = Arm64FindDevicePool(
            boot,
            sizes[i],
            alignment,
            poolOut,
            reasonOut,
            nodeOut
        );
        if (status == OS_EOK) {
            if (i != 0) {
                g_missedPoolSize = sizes[0];
                g_smallerPoolSize = sizes[i];
            }
            *placementOut = Arm64DevicePoolDeviceTree;
            return OS_EOK;
        } else if (status != OS_ENOENT) {
            return status;
        }
    }
    return status;
}

void
RpiDevicePoolReport(void)
{
    if (g_missedPoolSize == 0) {
        return;
    }

    WARNING("RpiDevicePoolReport: no free RAM region fits a device pool of %llu bytes, "
            "using %llu bytes. Windows with large images will not fit",
            (unsigned long long)g_missedPoolSize, (unsigned long long)g_smallerPoolSize);
}
