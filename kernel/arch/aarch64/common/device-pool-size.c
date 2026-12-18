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
 * Device pool size of the generic ARM64 platform (ACPI machines). Raspberry
 * Pi builds use rpi/device-pool-size.c instead.
 */

#include "platform.h"
#include "private.h"

// 16 MiB, in whole 2 MiB ARM64_BLOCK_SIZE blocks. Each SMMU unit that is
// started takes 2 MiB of it for its tables, and the GICv3 ITS takes its
// tables from it as well. The rest is for the DMA buffers of the drivers.
#define __GENERIC_DEVICE_POOL_SIZE 0x1000000U

_Static_assert(
    __GENERIC_DEVICE_POOL_SIZE != 0 && (__GENERIC_DEVICE_POOL_SIZE % ARM64_BLOCK_SIZE) == 0,
    "Generic ARM64 device pool size must be a nonzero multiple of ARM64_BLOCK_SIZE"
);

size_t
Arm64PlatformDevicePoolSize(void)
{
    return __GENERIC_DEVICE_POOL_SIZE;
}
