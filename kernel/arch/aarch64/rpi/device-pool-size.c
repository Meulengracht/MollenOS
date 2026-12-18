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
 * common/device-pool-size.c instead.
 */

#include "../common/platform.h"
#include "../common/private.h"

// 48 MiB, in whole 2 MiB ARM64_BLOCK_SIZE blocks. No Raspberry Pi driver has
// an IOMMU to use today, so the display reads its images from physically
// contiguous memory, which only this pool gives. The size covers:
// - 16 MiB for the other drivers, the 4 MiB page table of the V3D GPU
//   included. This is the size of the generic platform.
// - Three 1920x1080 images of 32 bits for the display (3 x 8,294,400 bytes,
//   about 23.7 MiB).
// The sum is rounded up to 48 MiB, which also leaves room for the 4 MiB of
// tables the Raspberry Pi 5 IOMMU driver will take (docs/display-driver-design.md,
// section 7.2). The pool is placed where every DMA route of the device tree
// reaches it, which is below 1 GiB on the Pi 4. On a Pi 4 with 1 GB of RAM
// the pool is close to 5% of the RAM, set aside for the whole boot.
#define __RPI_DEVICE_POOL_SIZE 0x3000000U

_Static_assert(
    __RPI_DEVICE_POOL_SIZE != 0 && (__RPI_DEVICE_POOL_SIZE % ARM64_BLOCK_SIZE) == 0,
    "Raspberry Pi device pool size must be a nonzero multiple of ARM64_BLOCK_SIZE"
);

size_t
Arm64PlatformDevicePoolSize(void)
{
    return __RPI_DEVICE_POOL_SIZE;
}
