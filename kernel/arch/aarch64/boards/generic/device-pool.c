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
 * Pi builds use boards/rpi/device-pool.c instead.
 */

#include <arm64/board.h>
#include <arm64/memory.h>
#include <component/memory.h>

// 16 MiB, in whole 2 MiB ARM64_BLOCK_SIZE blocks. Each SMMU unit that is
// started takes 2 MiB of it for its tables, and the GICv3 ITS takes its
// tables from it as well. The rest is for the DMA buffers of the drivers.
#define __GENERIC_DEVICE_POOL_SIZE 0x1000000U

_Static_assert(
    __GENERIC_DEVICE_POOL_SIZE != 0 && (__GENERIC_DEVICE_POOL_SIZE % ARM64_BLOCK_SIZE) == 0,
    "Generic ARM64 device pool size must be a nonzero multiple of ARM64_BLOCK_SIZE"
);

// ACPI gives no DMA windows, so the placement is tried in this order and the
// first fit wins:
// 1. Below 2 GiB, where 31-bit and 32-bit devices reach the pool. Machines
//    with RAM there keep the pool where it has always been.
// 2. Below 4 GiB, where 32-bit devices still reach it.
// 3. The free RAM entry with the lowest address that fits (__FitLowestEntry),
//    when RAM starts above 4 GiB. Devices limited to 32-bit addresses then
//    cannot use the pool without an IOMMU, and ArchMmuGetDevicePool says so.
// Steps 1 and 2 are the entries of g_acpiPoolSteps. Each takes the highest
// fit below its limit, which leaves lower RAM to devices with narrow address
// limits. Step 3 has no limit. Arm64ValidateBootMemory runs before the pool
// is chosen and rejects RAM above the identity window, so every free RAM
// entry lies inside the window and may hold the pool.
struct __AcpiPoolStep {
    paddr_t                       Limit;
    enum Arm64DevicePoolPlacement Placement;
};

static const struct __AcpiPoolStep g_acpiPoolSteps[] = {
    { ARM64_MEMORY_MASK_LOW, Arm64DevicePoolBelow2GiB },
    { ARM64_MEMORY_MASK_32,  Arm64DevicePoolBelow4GiB }
};

// Finds the free RAM entry with the lowest address that holds a pool of
// poolSize bytes, so a pool above 4 GiB stays as low as it can. The entries
// are tried from the lowest base upwards, and the shared search is asked for
// a fit inside each one in turn. Within the entry it still takes the highest
// fit. The memory map must have passed Arm64ValidateBootMemory, so no entry
// wraps around.
static oserr_t
__FitLowestEntry(
    _In_    const struct VBoot*   boot,
    _In_    size_t                poolSize,
    _In_    size_t                alignment,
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
                (!first && entry->PhysicalBase <= tried)) {
                continue;
            }
            if (next == NULL || entry->PhysicalBase < next->PhysicalBase) {
                next = entry;
            }
        }
        if (next == NULL) {
            return OS_ENOENT;
        }

        // The window is this one entry.
        range.Base = next->PhysicalBase;
        range.Limit = next->PhysicalBase + next->Length - 1;
        status = SystemMemoryFitDeviceRegionInRanges(
            boot,
            poolSize,
            alignment,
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

oserr_t
Arm64BoardFindDevicePool(
    _In_    const struct VBoot*            boot,
    _In_    size_t                         alignment,
    _InOut_ PlatformDevicePool_t*          poolOut,
    _Out_   enum Arm64DevicePoolPlacement* placementOut,
    _Out_   const char**                   reasonOut,
    _Out_   const char**                   nodeOut)
{
    oserr_t status;

    *nodeOut = "";
    *placementOut = Arm64DevicePoolNotPlaced;

    for (size_t i = 0; i < sizeof(g_acpiPoolSteps) / sizeof(g_acpiPoolSteps[0]); i++) {
        const struct __AcpiPoolStep* step = &g_acpiPoolSteps[i];

        status = SystemMemoryFitDeviceRegion(
            boot,
            __GENERIC_DEVICE_POOL_SIZE,
            step->Limit,
            alignment,
            &poolOut->Base,
            &poolOut->Length
        );
        if (status == OS_EOK) {
            *placementOut = step->Placement;
            return OS_EOK;
        }
        if (status != OS_ENOENT) {
            *reasonOut = "the pool search failed";
            return status;
        }
    }

    status = __FitLowestEntry(boot, __GENERIC_DEVICE_POOL_SIZE, alignment, poolOut);
    if (status == OS_EOK) {
        *placementOut = Arm64DevicePoolLowestRam;
        return OS_EOK;
    } else if (status != OS_ENOENT) {
        *reasonOut = "the pool search failed";
        return status;
    }

    *reasonOut = "no free RAM fits the pool below 2 GiB, below 4 GiB or in any free RAM entry";
    return status;
}
