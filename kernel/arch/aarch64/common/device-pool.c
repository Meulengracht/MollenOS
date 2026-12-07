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

#include "device-pool.h"
#include "private.h"
#include "../devicetree/device-pool-fdt.h"
#include <debug.h>
#include <string.h>

// Where the pool was placed, for the log line in MmuGetDevicePool. NotPlaced
// while no pool is selected.
enum __DevicePoolPlacement {
    DevicePoolNotPlaced,
    DevicePoolDeviceTree,
    DevicePoolBelow2GiB,
    DevicePoolBelow4GiB,
    DevicePoolLowestRam
};

// Saved on the boot CPU before the MMU turns on, then handed off to generic
// memory setup once early boot finishes. Length stays zero when no pool was
// found. If selection fails before logging is ready, g_poolReason and
// g_poolNode hold the details until MmuGetDevicePool runs (g_poolNode points
// straight into the DTB in firmware RAM).
static PlatformDevicePool_t       g_pool;
static oserr_t                    g_poolStatus = OS_ENOTSUPPORTED;
static const char*                g_poolReason = "no pool was selected";
static const char*                g_poolNode = "";
static enum __DevicePoolPlacement g_poolPlacement;

#if !defined(__OSCONFIG_DEVICETREE_SUPPORT)
// How a step of the ACPI placement looks for RAM below its limit. Highest
// takes the highest fit, which leaves lower RAM to devices with narrow
// address limits. LowestEntry takes the free RAM entry with the lowest
// address that fits, so a pool above 4 GiB stays as low as it can.
enum __AcpiPoolSearch {
    AcpiPoolSearchHighest,
    AcpiPoolSearchLowestEntry
};

// One step of the ACPI placement. ACPI gives no DMA windows, so the steps are
// tried in order and the first that fits wins:
// 1. Below 2 GiB, where 31-bit and 32-bit devices reach the pool. Machines
//    with RAM there keep the pool where it has always been.
// 2. Below 4 GiB, where 32-bit devices still reach it.
// 3. The lowest free RAM that fits below the identity limit, when RAM starts
//    above 4 GiB. Devices limited to 32-bit addresses then cannot use the
//    pool without an IOMMU, and MmuGetDevicePool says so.
struct __AcpiPoolStep {
    paddr_t                    Limit;
    enum __AcpiPoolSearch      Search;
    enum __DevicePoolPlacement Placement;
};

static const struct __AcpiPoolStep g_acpiPoolSteps[] = {
    { ARM64_MEMORY_MASK_LOW,      AcpiPoolSearchHighest,     DevicePoolBelow2GiB },
    { ARM64_MEMORY_MASK_32,       AcpiPoolSearchHighest,     DevicePoolBelow4GiB },
    { ARM64_MEMORY_MASK_IDENTITY, AcpiPoolSearchLowestEntry, DevicePoolLowestRam }
};

// Finds the free RAM entry with the lowest address that holds the pool below
// limit. The entries are tried from the lowest base upwards, and the shared
// search is asked for a fit inside each one in turn. Within the entry it
// still takes the highest fit. Each entry is cut at limit, so free RAM above
// the identity window, which the map keeps as Available, is never used.
static oserr_t
__FitLowestEntry(
    _In_    const struct VBoot*   boot,
    _In_    paddr_t               limit,
    _InOut_ PlatformDevicePool_t* pool)
{
    const struct VBootMemoryEntry* entries = (const void*)(uintptr_t)boot->Memory.Entries;
    uint64_t                       tried = 0;
    bool                           first = true;

    for (;;) {
        const struct VBootMemoryEntry* next = NULL;
        SystemMemoryPhysicalRange_t    range;
        oserr_t                        status;

        // The next free entry above the last one tried. The map is not
        // sorted, and entries do not overlap.
        for (uint32_t i = 0; i < boot->Memory.NumberOfEntries; i++) {
            const struct VBootMemoryEntry* entry = &entries[i];

            if (entry->Type != VBootMemoryType_Available || entry->Length == 0 ||
                entry->PhysicalBase > limit || (!first && entry->PhysicalBase <= tried)) {
                continue;
            }
            if (next == NULL || entry->PhysicalBase < next->PhysicalBase) {
                next = entry;
            }
        }
        if (next == NULL) {
            return OS_ENOENT;
        }

        // The window is this one entry, cut at limit. The checks avoid adding
        // base and length, which could overflow.
        range.Base = next->PhysicalBase;
        range.Limit = next->Length - 1 > limit - next->PhysicalBase
            ? limit : next->PhysicalBase + next->Length - 1;
        status = SystemMemoryFitDeviceRegionInRanges(
            boot,
            ARM64_DEVICE_POOL_SIZE,
            ARM64_BLOCK_SIZE,
            &range,
            1,
            &pool->Base,
            &pool->Length
        );
        if (status != OS_ENOENT) {
            return status;
        }
        tried = next->PhysicalBase;
        first = false;
    }
}

// Tries the ACPI placement steps in order. On failure, reason names all of
// them.
static oserr_t
__FitAcpiPool(
    _In_    const struct VBoot*   boot,
    _InOut_ PlatformDevicePool_t* pool)
{
    oserr_t status = OS_ENOENT;

    for (size_t i = 0; i < sizeof(g_acpiPoolSteps) / sizeof(g_acpiPoolSteps[0]); i++) {
        const struct __AcpiPoolStep* step = &g_acpiPoolSteps[i];

        if (step->Search == AcpiPoolSearchHighest) {
            status = SystemMemoryFitDeviceRegion(
                boot,
                ARM64_DEVICE_POOL_SIZE,
                step->Limit,
                ARM64_BLOCK_SIZE,
                &pool->Base,
                &pool->Length
            );
        } else {
            status = __FitLowestEntry(boot, step->Limit, pool);
        }

        if (status == OS_EOK) {
            g_poolPlacement = step->Placement;
            return OS_EOK;
        }
        if (status != OS_ENOENT) {
            g_poolReason = "the pool search failed";
            return status;
        }
    }

    g_poolReason = "no free RAM fits the pool below 2 GiB, below 4 GiB or anywhere below the identity limit";
    return status;
}
#endif

// Text for the log line that says where the pool was placed.
static const char*
__PlacementText(
    _In_ enum __DevicePoolPlacement placement)
{
    switch (placement) {
        case DevicePoolDeviceTree:
            return "within the Device Tree DMA routes";
        case DevicePoolBelow2GiB:
            return "below 2 GiB";
        case DevicePoolBelow4GiB:
            return "below 4 GiB";
        case DevicePoolLowestRam:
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
    g_poolPlacement = DevicePoolNotPlaced;
    if (boot == NULL) {
        g_poolReason = "no boot information";
        g_poolStatus = OS_EINVALPARAMS;
        return g_poolStatus;
    }

#if defined(__OSCONFIG_DEVICETREE_SUPPORT)
    g_poolStatus = Arm64FindDevicePool(
        boot,
        ARM64_DEVICE_POOL_SIZE,
        ARM64_BLOCK_SIZE,
        &pool,
        &g_poolReason,
        &g_poolNode
    );
    if (g_poolStatus == OS_EOK) {
        g_poolPlacement = DevicePoolDeviceTree;
    }
#else
    // ACPI platforms give no DMA windows, see g_acpiPoolSteps.
    g_poolStatus = __FitAcpiPool(boot, &pool);
#endif
    if (g_poolStatus != OS_EOK) {
        g_poolPlacement = DevicePoolNotPlaced;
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
MmuGetDevicePool(
    _Out_ PlatformDevicePool_t* poolOut)
{
    // Selection already happened before the MMU enabled. Logging is up now,
    // so print any saved failure once here and return the result.
    if (poolOut == NULL) {
        return OS_EINVALPARAMS;
    }

    if (g_poolStatus != OS_EOK) {
        ERROR("MmuGetDevicePool: device pool unavailable (%u), device allocations will fail: %s %s",
              g_poolStatus, g_poolReason, g_poolNode);
        return g_poolStatus;
    }

    // Say once where the pool went. A pool above 4 GiB is a warning, as
    // devices limited to 32-bit addresses cannot reach it without an IOMMU.
    if (g_poolPlacement == DevicePoolLowestRam) {
        WARNING("MmuGetDevicePool: device pool at 0x%llx placed %s, devices limited to 32-bit "
                "addresses cannot use it without translation",
                (unsigned long long)g_pool.Base, __PlacementText(g_poolPlacement));
    } else {
        DEBUG("MmuGetDevicePool: device pool at 0x%llx placed %s",
              (unsigned long long)g_pool.Base, __PlacementText(g_poolPlacement));
    }

    *poolOut = g_pool;
    return OS_EOK;
}
