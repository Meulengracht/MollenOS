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
 * ARM64 boot device pool selection
 */

#include <arm64/board.h>
#include <arm64/device-pool.h>
#include <arm64/memory.h>
#include <debug.h>
#include <string.h>

// Saved on the boot CPU before the MMU turns on, then handed off to generic
// memory setup once early boot finishes. Length stays zero when no pool was
// found. If selection fails before logging is ready, g_poolReason and
// g_poolNode hold the details until ArchMmuGetDevicePool runs (g_poolNode points
// straight into the DTB in firmware RAM).
static PlatformDevicePool_t          g_pool;
static oserr_t                       g_poolStatus = OS_ENOTSUPPORTED;
static const char*                   g_poolReason = "no pool was selected";
static const char*                   g_poolNode = "";
static enum Arm64DevicePoolPlacement g_poolPlacement;

// Text for the log line that says where the pool was placed.
static const char*
__PlacementText(
    _In_ enum Arm64DevicePoolPlacement placement)
{
    switch (placement) {
        case Arm64DevicePoolDeviceTree:
            return "within the Device Tree DMA routes";
        case Arm64DevicePoolBelow2GiB:
            return "below 2 GiB";
        case Arm64DevicePoolBelow4GiB:
            return "below 4 GiB";
        case Arm64DevicePoolLowestRam:
            return "in the lowest RAM that fits, above 4 GiB";
        default:
            return "nowhere";
    }
}

oserr_t
Arm64PrepareDevicePool(
    _In_ const struct VBoot* boot)
{
    // ARM64 devices are often non-coherent with CPU caches, so the pool is
    // always mapped as uncached Normal RAM.
    PlatformDevicePool_t pool = { .Cached = false };

    g_pool = pool;
    g_poolReason = "";
    g_poolNode = "";
    g_poolPlacement = Arm64DevicePoolNotPlaced;
    if (boot == NULL) {
        g_poolReason = "no boot information";
        g_poolStatus = OS_EINVALPARAMS;
        return g_poolStatus;
    }

    g_poolStatus = Arm64BoardFindDevicePool(
        boot,
        ARM64_BLOCK_SIZE,
        &pool,
        &g_poolPlacement,
        &g_poolReason,
        &g_poolNode
    );
    if (g_poolStatus != OS_EOK) {
        g_poolPlacement = Arm64DevicePoolNotPlaced;
        return g_poolStatus;
    }

    g_pool = pool;
    return OS_EOK;
}

PlatformDevicePool_t
Arm64SelectedDevicePool(void)
{
    return g_pool;
}

oserr_t
ArchMmuGetDevicePool(
    _Out_ PlatformDevicePool_t* poolOut)
{
    // Selection already happened before the MMU enabled. Logging is up now,
    // so print any saved failure once here and return the result.
    if (poolOut == NULL) {
        return OS_EINVALPARAMS;
    }

    if (g_poolStatus != OS_EOK) {
        ERROR("ArchMmuGetDevicePool: device pool unavailable (%u), device allocations will fail: %s %s",
              g_poolStatus, g_poolReason, g_poolNode);
        return g_poolStatus;
    }

    // Say once where the pool went. A pool above 4 GiB is a warning, as
    // devices limited to 32-bit addresses cannot reach it without an IOMMU.
    if (g_poolPlacement == Arm64DevicePoolLowestRam) {
        WARNING("ArchMmuGetDevicePool: device pool at 0x%llx placed %s, devices limited to 32-bit "
                "addresses cannot use it without translation",
                (unsigned long long)g_pool.Base, __PlacementText(g_poolPlacement));
    } else {
        DEBUG("ArchMmuGetDevicePool: device pool at 0x%llx placed %s",
              (unsigned long long)g_pool.Base, __PlacementText(g_poolPlacement));
    }

    *poolOut = g_pool;
    return OS_EOK;
}
