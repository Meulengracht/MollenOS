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

#include <arm64/boot-memory.h>
#include <debug.h>

#define BOOT_PAGE_MASK 0xFFF

// The memory map descriptor saved by Arm64BootMemorySaveMap. NumberOfEntries
// stays 0 until a map is saved, as a map without entries is never saved.
static struct VBootMemory g_savedMap;

int
Arm64BootMemoryIsRam(
    _In_ const struct VBootMemoryEntry* entry)
{
    return entry->Type != VBootMemoryType_Reserved &&
        !(entry->Attributes & VBOOT_MEMORY_NO_MAP);
}

bool
Arm64BootMemoryRangeIsFirmware(
    _In_ const struct VBoot* boot,
    _In_ uint64_t            base,
    _In_ uint64_t            length,
    _In_ uint64_t            limit)
{
    const struct VBootMemoryEntry* entries = (const void*)(uintptr_t)boot->Memory.Entries;
    uint64_t                       covered;

    if (length == 0 || base >= limit || length > limit - base) {
        return false;
    }

    // The loader's map may split one region over several entries, so keep
    // looking for the entry that holds the next uncovered byte.
    while (length != 0) {
        covered = 0;
        for (uint32_t i = 0; i < boot->Memory.NumberOfEntries; i++) {
            if (entries[i].Type != VBootMemoryType_Firmware ||
                (entries[i].Attributes & VBOOT_MEMORY_NO_MAP) || base < entries[i].PhysicalBase ||
                base - entries[i].PhysicalBase >= entries[i].Length) {
                continue;
            }

            covered = entries[i].Length - (base - entries[i].PhysicalBase);
            break;
        }

        if (covered == 0) {
            return false;
        }

        if (covered >= length) {
            return true;
        }

        base += covered;
        length -= covered;
    }
    return true;
}

oserr_t
Arm64ValidateBootMemory(
    _In_ const struct VBoot* boot,
    _In_ uint64_t            identityLimit)
{
    const struct VBootMemoryEntry* entries;
    uint64_t                       mapLength;

    // This runs before the shared machine initialization, so the version must
    // be checked here. Otherwise a loader that uses the old meaning of Reserved
    // and Firmware could end up affecting the page tables.
    if (!boot || boot->Magic != VBOOT_MAGIC || boot->Version != VBOOT_VERSION) {
        return OS_ENOTSUPPORTED;
    }

    if (boot->Memory.EntrySize != sizeof(*entries) || !boot->Memory.NumberOfEntries) {
        return OS_ENOTSUPPORTED;
    }

    mapLength = (uint64_t)boot->Memory.NumberOfEntries * sizeof(*entries);
    if (!boot->Memory.Entries || boot->Memory.Entries >= identityLimit ||
        mapLength > identityLimit - boot->Memory.Entries) {
        return OS_ENOTSUPPORTED;
    }

    entries = (const void*)(uintptr_t)boot->Memory.Entries;

    for (uint32_t i = 0; i < boot->Memory.NumberOfEntries; i++) {
        const struct VBootMemoryEntry* entry = &entries[i];
        uint64_t                       base;
        uint64_t                       end;
        int                            ram;
        int                            previousRam;
        
        if ((unsigned int)entry->Type > VBootMemoryType_DevicePool ||
            !entry->Length || entry->Length > UINT64_MAX - entry->PhysicalBase) {
            return OS_ENOTSUPPORTED;
        }
        
        ram = Arm64BootMemoryIsRam(entry);
        base = entry->PhysicalBase;
        end = base + entry->Length;
        if (ram) {
            // Only known RAM must fit below the identity limit and is rounded
            // to pages. An MMIO reservation high up that we never map should
            // not take up identity space or fail this check.
            if (end > identityLimit) {
                return OS_ENOTSUPPORTED;
            }
            base &= ~BOOT_PAGE_MASK;
            end = (end + BOOT_PAGE_MASK) & ~BOOT_PAGE_MASK;
        }
        
        if (entry->Type == VBootMemoryType_Available || entry->Type == VBootMemoryType_DevicePool) {
            // The physical allocator works on whole pages and does not know
            // about NO_MAP. So free RAM must be page aligned and mappable, or
            // we reject the map instead of handing out RAM we can't access.
            if (!ram || ((entry->PhysicalBase | entry->Length) & BOOT_PAGE_MASK)) {
                return OS_ENOTSUPPORTED;
            }
        }

        for (uint32_t j = 0; j < i; j++) {
            const struct VBootMemoryEntry* previous = &entries[j];
            uint64_t                       previousBase = previous->PhysicalBase;
            uint64_t                       previousEnd = previousBase + previous->Length;
            
            if (entry->PhysicalBase < previousEnd && previousBase < entry->PhysicalBase + entry->Length) {
                return OS_ENOTSUPPORTED;
            }
            
            previousRam = Arm64BootMemoryIsRam(previous);
            if (previousRam) {
                previousBase &= ~BOOT_PAGE_MASK;
                previousEnd = (previousEnd + BOOT_PAGE_MASK) & ~BOOT_PAGE_MASK;
            }

            if (base >= previousEnd || previousBase >= end) {
                continue;
            }

            // Two entries can be apart byte-wise but still share a page once
            // they are rounded. RAM can only share a page with RAM of the same
            // kind. We must never round RAM into a Reserved or NO_MAP entry, or
            // put device pool (uncached) RAM and cached RAM in the same page.
            if (ram != previousRam ||
                ((entry->Type == VBootMemoryType_DevicePool) !=
                 (previous->Type == VBootMemoryType_DevicePool))) {
                return OS_ENOTSUPPORTED;
            }
        }
    }
    return OS_EOK;
}

static unsigned int
__AddCacheRange(
    _Out_ struct Arm64BootCacheRange*  ranges,
    _In_  unsigned int                 count,
    _In_  uint64_t                     base,
    _In_  uint64_t                     length,
    _In_  enum Arm64BootCacheOperation operation)
{
    // An absent resource has a zero length. It needs no cache work.
    if (length == 0) {
        return count;
    }

    ranges[count].Base = (uintptr_t)base;
    ranges[count].Length = (size_t)length;
    ranges[count].Operation = operation;
    return count + 1;
}

unsigned int
Arm64BootCacheRanges(
    _In_  const struct VBoot*        boot,
    _Out_ struct Arm64BootCacheRange ranges[ARM64_BOOT_CACHE_RANGE_COUNT])
{
    unsigned int count = 0;

    // Already read or written with the cache off: RAM holds the right values.
    count = __AddCacheRange(ranges, count, (uintptr_t)boot, sizeof(*boot),
        Arm64BootCacheInvalidate);
    count = __AddCacheRange(ranges, count, boot->Memory.Entries,
        (uint64_t)boot->Memory.NumberOfEntries * boot->Memory.EntrySize,
        Arm64BootCacheInvalidate);
    count = __AddCacheRange(ranges, count, boot->Kernel.Base, boot->Kernel.Length,
        Arm64BootCacheInvalidate);
    count = __AddCacheRange(ranges, count, boot->Stack.Base, boot->Stack.Length,
        Arm64BootCacheInvalidate);

    // Only read after the cache is on: a dirty line may be the newest copy.
    count = __AddCacheRange(ranges, count, boot->DeviceTree.PhysicalBase,
        boot->DeviceTree.Length, Arm64BootCacheCleanInvalidate);
    count = __AddCacheRange(ranges, count, boot->Phoenix.Base, boot->Phoenix.Length,
        Arm64BootCacheCleanInvalidate);
    count = __AddCacheRange(ranges, count, boot->Ramdisk.Data, boot->Ramdisk.Length,
        Arm64BootCacheCleanInvalidate);
    return count;
}

oserr_t
Arm64BootMemorySaveMap(
    _In_ const struct VBoot* boot)
{
    // Only the descriptor is copied. The entries stay where the loader put
    // them, in RAM the kernel never allocates.
    if (boot == NULL || boot->Memory.NumberOfEntries == 0 || boot->Memory.Entries == 0 ||
        boot->Memory.EntrySize != sizeof(struct VBootMemoryEntry)) {
        return OS_EINVALPARAMS;
    }

    g_savedMap = boot->Memory;
    return OS_EOK;
}

oserr_t
Arm64BootMemoryFirstMatch(
    _In_  uint64_t                     base,
    _In_  uint64_t                     end,
    _Out_ struct Arm64BootMemoryRange* piece)
{
    const struct VBootMemoryEntry* entries;
    uint64_t                       gapEnd;

    if (piece == NULL) {
        ERROR("Arm64BootMemoryFirstMatch: result is missing");
        return OS_EINVALPARAMS;
    }

    // An end below base is what a caller gets when base + length overflows.
    if (end <= base) {
        ERROR("Arm64BootMemoryFirstMatch: invalid range 0x%llx-0x%llx",
              (unsigned long long)base, (unsigned long long)end);
        return OS_EINVALPARAMS;
    }

    if (g_savedMap.NumberOfEntries == 0) {
        return OS_ENOENT;
    }

    entries = (const void*)(uintptr_t)g_savedMap.Entries;

    // Entries never overlap, so at most one entry holds base. The checks are
    // written as differences from the entry start, so an entry that ends at
    // the very top of the address space does not overflow.
    for (uint32_t i = 0; i < g_savedMap.NumberOfEntries; i++) {
        const struct VBootMemoryEntry* entry = &entries[i];
        uint64_t                       remaining;

        if (base < entry->PhysicalBase || base - entry->PhysicalBase >= entry->Length) {
            continue;
        }

        remaining = entry->Length - (base - entry->PhysicalBase);
        piece->Start = base;
        piece->End = remaining < end - base ? base + remaining : end;
        piece->Listing = Arm64BootMemoryVisibilityMemoryMap;
        piece->Type = entry->Type;
        piece->Attributes = entry->Attributes;
        return OS_EOK;
    }

    // No entry holds base. The map is not sorted, so every entry must be
    // checked to find the lowest start inside the range. The gap ends there.
    gapEnd = end;
    for (uint32_t i = 0; i < g_savedMap.NumberOfEntries; i++) {
        if (entries[i].PhysicalBase > base && entries[i].PhysicalBase < gapEnd) {
            gapEnd = entries[i].PhysicalBase;
        }
    }

    piece->Start = base;
    piece->End = gapEnd;
    piece->Listing = Arm64BootMemoryVisibilityNone;
    piece->Type = VBootMemoryType_Reserved;
    piece->Attributes = 0;
    return OS_EOK;
}
