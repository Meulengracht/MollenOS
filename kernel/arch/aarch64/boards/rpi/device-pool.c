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
 * boards/generic/device-pool.c instead.
 */

#include <arm64/board.h>
#include <arm64/boot-memory.h>
#include <arm64/memory.h>
#include <arm64/device-pool-fdt.h>
#include <fdt/reader.h>
#include <string.h>

// Pool sizes in whole 2 MiB ARM64_BLOCK_SIZE blocks:
// - Raspberry Pi 4 (BCM2711) has no IOMMU in front of the scaler, so display
//   scanbuffers must come from physically contiguous memory in this pool:
//   16 MiB for other drivers (including the 4 MiB V3D page table) plus three
//   1920x1080 32-bit images (about 23.7 MiB), rounded up to 48 MiB.
// - Raspberry Pi 5 / CM5 (BCM2712) routes display scanbuffers through iommu4
//   from scattered system RAM, so the pool only needs 24 MiB: 16 MiB base
//   (including the 4 MiB V3D page table), 4 MiB for iommu4 page tables, and
//   4 MiB headroom.
// The pool is placed where every direct DMA route of the device tree reaches
// it, which is below 1 GiB on the Pi 4.
#define __RPI4_DEVICE_POOL_SIZE 0x3000000U
#define __RPI5_DEVICE_POOL_SIZE 0x1800000U

_Static_assert(
    __RPI4_DEVICE_POOL_SIZE != 0 && (__RPI4_DEVICE_POOL_SIZE % ARM64_BLOCK_SIZE) == 0,
    "Raspberry Pi 4 device pool size must be a nonzero multiple of ARM64_BLOCK_SIZE"
);
_Static_assert(
    __RPI5_DEVICE_POOL_SIZE != 0 && (__RPI5_DEVICE_POOL_SIZE % ARM64_BLOCK_SIZE) == 0,
    "Raspberry Pi 5 device pool size must be a nonzero multiple of ARM64_BLOCK_SIZE"
);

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

static size_t
__DevicePoolSizeForBoard(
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
        return __RPI4_DEVICE_POOL_SIZE;
    }

    bytes = (const uint8_t*)(uintptr_t)boot->DeviceTree.PhysicalBase;
    status = FdtParseHeader(bytes, boot->DeviceTree.Length, &header);
    if (status != OS_EOK) {
        return __RPI4_DEVICE_POOL_SIZE;
    }

    status = FdtParseStructure(
        bytes + header.OffDtStruct,
        header.SizeDtStruct,
        (const char*)bytes + header.OffDtStrings,
        header.SizeDtStrings,
        &parser
    );
    if (status != OS_EOK) {
        return __RPI4_DEVICE_POOL_SIZE;
    }

    return match.IsBcm2712 ? __RPI5_DEVICE_POOL_SIZE : __RPI4_DEVICE_POOL_SIZE;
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
    size_t  poolSize = __DevicePoolSizeForBoard(boot);
    oserr_t status;

    status = Arm64FindDevicePool(
        boot,
        poolSize,
        alignment,
        poolOut,
        reasonOut,
        nodeOut
    );
    if (status != OS_EOK) {
        *placementOut = Arm64DevicePoolNotPlaced;
        return status;
    }

    *placementOut = Arm64DevicePoolDeviceTree;
    return OS_EOK;
}
