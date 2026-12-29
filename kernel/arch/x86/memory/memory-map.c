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
 * x86 copy of the boot memory map (X86MemoryMapSave), and the classification
 * of physical ranges (ArchFirmwareClassifyMemory) for ACPICA's mappings,
 * FirmwareMemoryMap and the RAM check of RegisterSystemDeviceIo. It also finds
 * the entries of the map (ArchFirmwareFindMemoryEntry). Built in
 * every x86 kernel, with and without ACPI, as the device I/O check needs it
 * in both.
 */

#define __MODULE "MEMMAP"

#include <arch/firmware.h>
#include <arch/mmu.h>
#include <x86/memory-map.h>
#include <debug.h>
#include <memoryspace.h>

// Memory below 1 MiB has its own rule (__ClassOfReserved).
#define __LOW_MEMORY_END   0x100000ULL
// The legacy VGA window, 0xA0000 to 0xBFFFF. It holds the video memory of a
// VGA card, so it is device registers and never RAM.
#define __VGA_WINDOW_START 0xA0000ULL
#define __VGA_WINDOW_END   0xC0000ULL

/**
 * How much of the loader's memory map the kernel kept.
 */
enum __MemoryMapState {
    // X86MemoryMapSave has not run yet. Every range is answered as kernel RAM.
    __MemoryMapNotSaved,
    // Every entry was kept.
    __MemoryMapSaved,
    // Every entry that is not Reserved was kept, but some Reserved entries did
    // not fit. The class of a range is the same without them. The map can't be
    // listed any more (ArchFirmwareFindMemoryEntry).
    __MemoryMapReservedMissing,
    // Some entries that are not Reserved did not fit. A range that no kept
    // entry covers may be RAM, so it is answered as kernel RAM.
    __MemoryMapPartial
};

// The copy of the loader's memory map. It is written once during boot, before
// any other core runs, and only read after that.
static struct VBootMemoryEntry g_savedEntries[X86_MEMORY_MAP_CAPACITY];
static uint32_t                g_savedEntryCount;
static enum __MemoryMapState   g_savedMapState;

/**
 * One range of a physical range, as __FirstRange reports it. Start and End
 * are physical addresses, End is exclusive. Entry is the kept entry that
 * holds the range, or NULL when no kept entry lists it.
 */
struct __MemoryRange {
    uint64_t                       Start;
    uint64_t                       End;
    const struct VBootMemoryEntry* Entry;
};

/**
 * @brief Appends one entry to the saved table if there is room.
 *
 * @param entry The entry to copy.
 * @return true if the entry was copied, false if the table is full.
 */
static bool
__SaveEntry(
    _In_ const struct VBootMemoryEntry* entry)
{
    if (g_savedEntryCount == X86_MEMORY_MAP_CAPACITY) {
        return false;
    }
    g_savedEntries[g_savedEntryCount++] = *entry;
    return true;
}

oserr_t
X86MemoryMapSave(
    _In_ const struct VBoot* boot)
{
    const struct VBootMemoryEntry* entries;
    uint32_t                       entryCount;
    uint32_t                       droppedRam = 0;
    uint32_t                       droppedReserved = 0;

    // The BIOS loader leaves EntrySize at 0 (boot/bios/stage2/systems/
    // common16.inc), so 0 means an array of struct VBootMemoryEntry, as the
    // rest of the kernel reads it.
    if (boot == NULL || boot->Memory.NumberOfEntries == 0 || boot->Memory.Entries == 0 ||
        (boot->Memory.EntrySize != 0 && boot->Memory.EntrySize != sizeof(struct VBootMemoryEntry))) {
        ERROR("X86MemoryMapSave: the memory map from the loader can't be read");
        return OS_EINVALPARAMS;
    }

    entries = (const void*)(uintptr_t)boot->Memory.Entries;
    entryCount = boot->Memory.NumberOfEntries;
    g_savedEntryCount = 0;

    // Entries that are not Reserved go first. They tell RAM the kernel uses
    // from firmware RAM, so leaving one out changes answers.
    for (uint32_t i = 0; i < entryCount; i++) {
        if (entries[i].Length == 0 || entries[i].Type == VBootMemoryType_Reserved) {
            continue;
        }
        if (!__SaveEntry(&entries[i])) {
            droppedRam++;
        }
    }

    // Reserved entries fill the room that is left. One that does not fit
    // gets the same class as a gap in the map.
    for (uint32_t i = 0; i < entryCount; i++) {
        if (entries[i].Length == 0 || entries[i].Type != VBootMemoryType_Reserved) {
            continue;
        }
        if (!__SaveEntry(&entries[i])) {
            droppedReserved++;
        }
    }

    g_savedMapState = __MemoryMapSaved;
    if (droppedRam != 0) {
        g_savedMapState = __MemoryMapPartial;
    } else if (droppedReserved != 0) {
        g_savedMapState = __MemoryMapReservedMissing;
    }
    if (droppedRam != 0) {
        ERROR("X86MemoryMapSave: %u entries that are not Reserved did not fit (map of %u entries, room for %u), "
              "ranges outside the kept entries are answered as kernel RAM",
              droppedRam, entryCount, X86_MEMORY_MAP_CAPACITY);
    }
    if (droppedReserved != 0) {
        WARNING("X86MemoryMapSave: %u Reserved entries did not fit (map of %u entries, room for %u), "
                "ranges in them are logged as not in the memory map",
                droppedReserved, entryCount, X86_MEMORY_MAP_CAPACITY);
    }
    DEBUG("X86MemoryMapSave: kept %u of %u memory map entries", g_savedEntryCount, entryCount);
    return OS_EOK;
}

/**
 * @brief Gives the end of the first range of a range below 1 MiB.
 *
 * Below 1 MiB the class depends on the address (__ClassOfRange,
 * __ClassOfReserved). So a range must not cross the end of page 0, 0xA0000,
 * 0xC0000 or 1 MiB.
 *
 * @param base Start of the range.
 * @param end  End of the range so far, exclusive.
 * @return The first of those three addresses above base and below end, or
 *         end itself.
 */
static uint64_t
__LowMemoryRangeEnd(
    _In_ uint64_t base,
    _In_ uint64_t end)
{
    static const uint64_t boundaries[] = {
        X86_FIRMWARE_PAGE_END, __VGA_WINDOW_START, __VGA_WINDOW_END, __LOW_MEMORY_END
    };

    // The boundaries are in increasing order, so the first one above base is
    // the nearest.
    for (size_t i = 0; i < SIZEOF_ARRAY(boundaries); i++) {
        if (base < boundaries[i] && boundaries[i] < end) {
            return boundaries[i];
        }
    }
    return end;
}

/**
 * @brief Finds the first range of a range in the saved map.
 *
 * The range is the part of the range that one kept entry holds, or the gap up
 * to the next kept entry. The map is not sorted, so every entry is checked.
 * The checks are written as differences from the entry start, so an entry
 * that ends at the very top of the 64-bit address space does not overflow,
 * on i386 too.
 *
 * @param base  Start of the range.
 * @param end   End of the range, exclusive. Must be above base.
 * @param range Receives the range. range->End is above base and at most end.
 */
static void
__FirstRange(
    _In_  uint64_t              base,
    _In_  uint64_t              end,
    _Out_ struct __MemoryRange* range)
{
    uint64_t rangeEnd = end;

    range->Entry = NULL;
    for (uint32_t i = 0; i < g_savedEntryCount; i++) {
        const struct VBootMemoryEntry* entry = &g_savedEntries[i];
        uint64_t                       remaining;

        if (base < entry->PhysicalBase || base - entry->PhysicalBase >= entry->Length) {
            continue;
        }

        // Loaders don't give overlapping entries. If one did, the first
        // entry that holds base decides.
        remaining = entry->Length - (base - entry->PhysicalBase);
        if (remaining < end - base) {
            rangeEnd = base + remaining;
        }
        range->Entry = entry;
        break;
    }

    // No kept entry holds base. The gap ends where the nearest entry above
    // base starts.
    if (range->Entry == NULL) {
        for (uint32_t i = 0; i < g_savedEntryCount; i++) {
            if (g_savedEntries[i].PhysicalBase > base && g_savedEntries[i].PhysicalBase < rangeEnd) {
                rangeEnd = g_savedEntries[i].PhysicalBase;
            }
        }
    }

    range->Start = base;
    range->End = __LowMemoryRangeEnd(base, rangeEnd);
}

/**
 * @brief Gives the class of a range that a Reserved entry holds, or that no
 * entry lists.
 *
 * Above 1 MiB these are device registers: MMIO entries that the UEFI loader
 * passes on as Reserved, E820 reserved ranges such as the PCI configuration
 * window, and the PCI windows that no entry lists.
 *
 * Below 1 MiB the kernel never allocates them, as its page allocator only
 * takes Available entries. Firmware owns them: the extended BIOS data area
 * (E820 lists it as reserved, just below 0xA0000), the option ROM area from
 * 0xC0000 and the BIOS area from 0xE0000, where AML and ACPICA look for data.
 * So they are firmware RAM. The VGA window from 0xA0000 to 0xBFFFF is the
 * exception: it holds the memory of the VGA card, which is device registers.
 *
 * @param range A range from __FirstRange. It does not cross 0xA0000, 0xC0000
 *              or 1 MiB.
 * @return The class of the range.
 */
static enum FirmwareMemoryClass
__ClassOfReserved(
    _In_ const struct __MemoryRange* range)
{
    if (range->Start >= __LOW_MEMORY_END) {
        return FirmwareMemoryClassDevice;
    }
    if (range->Start >= __VGA_WINDOW_START && range->Start < __VGA_WINDOW_END) {
        return FirmwareMemoryClassDevice;
    }
    return FirmwareMemoryClassFirmwareRam;
}

/**
 * @brief Gives the class of one range of a range.
 *
 * ACPI reclaim and NVS entries are firmware RAM. Available, Firmware, Reclaim
 * and DevicePool entries are kernel RAM, as on AArch64. The page allocator
 * hands out Available RAM, and Firmware and Reclaim RAM holds the kernel
 * image, its stack, the ramdisk and the loader's data (the BIOS loader's map
 * at 0x9000 and its page tables are Reclaim). The kernel never gives any of
 * these back to firmware. An entry type the kernel does not know is kernel
 * RAM too, as nothing is known about the memory.
 *
 * Reserved entries and gaps get their class from __ClassOfReserved. When the
 * saved map is partial, a gap may be a RAM entry that was left out, so it is
 * kernel RAM. Page 0 is the exception to all of this: the kernel never uses
 * it, so it is firmware RAM whatever the map says.
 *
 * @param range A range from __FirstRange.
 * @return The class of the range.
 */
static enum FirmwareMemoryClass
__ClassOfRange(
    _In_ const struct __MemoryRange* range)
{
    // Page 0 is never handed out, whatever its entry says
    // (X86_FIRMWARE_PAGE_END). __LowMemoryRangeEnd ends a range there.
    if (range->Start < X86_FIRMWARE_PAGE_END) {
        return FirmwareMemoryClassFirmwareRam;
    }

    if (range->Entry == NULL) {
        if (g_savedMapState == __MemoryMapPartial) {
            return FirmwareMemoryClassKernelRam;
        }
        return __ClassOfReserved(range);
    }

    switch (range->Entry->Type) {
        case VBootMemoryType_Reserved:
            return __ClassOfReserved(range);
        case VBootMemoryType_ACPI:
        case VBootMemoryType_NVS:
            return FirmwareMemoryClassFirmwareRam;
        case VBootMemoryType_Firmware:
        case VBootMemoryType_Available:
        case VBootMemoryType_Reclaim:
        case VBootMemoryType_DevicePool:
            return FirmwareMemoryClassKernelRam;
    }

    // A type value the kernel does not know.
    return FirmwareMemoryClassKernelRam;
}

/**
 * @brief Orders the classes from the least to the most protected memory.
 *
 * A range that mixes classes is answered with its most protected class.
 *
 * @param memoryClass The class.
 * @return 0 for device registers, 1 for firmware RAM, 2 for kernel RAM.
 */
static int
__ClassRank(
    _In_ enum FirmwareMemoryClass memoryClass)
{
    switch (memoryClass) {
        case FirmwareMemoryClassDevice:
            return 0;
        case FirmwareMemoryClassFirmwareRam:
            return 1;
        case FirmwareMemoryClassKernelRam:
            return 2;
    }
    return 2;
}

/**
 * @brief Copies the memory map entry of a range into a classification.
 *
 * @param range             A range from __FirstRange, or NULL when there is
 *                          no range to report.
 * @param classificationOut Receives Listing and the entry fields. A range that
 *                          no kept entry lists gives FirmwareMemoryVisibilityNone.
 */
static void
__DescribeRange(
    _In_Opt_ const struct __MemoryRange*          range,
    _Out_    FirmwareMemoryClassification_t* classificationOut)
{
    if (range == NULL || range->Entry == NULL) {
        classificationOut->Listing         = FirmwareMemoryVisibilityNone;
        classificationOut->EntryAddress    = 0;
        classificationOut->EntryType       = 0;
        classificationOut->EntryAttributes = 0;
        return;
    }
    classificationOut->Listing         = FirmwareMemoryVisibilityMemoryMap;
    classificationOut->EntryAddress    = range->Start;
    classificationOut->EntryType       = (unsigned int)range->Entry->Type;
    classificationOut->EntryAttributes = range->Entry->Attributes;
}

/**
 * The x86 rule. The class comes from the memory map that X86MemoryMapSave
 * kept (__ClassOfRange), and the mapping flags are always MAPPING_NOCACHE,
 * the mapping ACPICA has always used on x86. So no mapping changes its memory
 * type because of the class.
 *
 * The range is walked range by range. A range that mixes classes is answered
 * with its most protected class (kernel RAM, then firmware RAM, then device
 * registers), and the first range of that class is reported. Callers refuse
 * such a range: FirmwareMemoryMap refuses kernel RAM, and the device I/O
 * check refuses anything that is not device registers. The hook itself never
 * fails on x86. All ranges get the same flags, so there is no memory type
 * conflict to refuse.
 *
 * Before the map is saved, and for a range that ends at the top of the 64-bit
 * address space, nothing is known about the range. It is answered as kernel
 * RAM and not listed, which every caller that checks the class refuses.
 */
oserr_t
ArchFirmwareClassifyMemory(
    _In_  uint64_t                             physical,
    _In_  size_t                               length,
    _Out_ FirmwareMemoryClassification_t* classificationOut)
{
    struct __MemoryRange     range;
    enum FirmwareMemoryClass rangeClass;
    uint64_t                 end = physical + length;

    classificationOut->MappingFlags = MAPPING_NOCACHE;
    if (g_savedMapState == __MemoryMapNotSaved || end <= physical) {
        classificationOut->Class = FirmwareMemoryClassKernelRam;
        __DescribeRange(NULL, classificationOut);
        return OS_EOK;
    }

    for (uint64_t current = physical; current < end; current = range.End) {
        __FirstRange(current, end, &range);
        rangeClass = __ClassOfRange(&range);

        // The first range decides unless a later range is more protected.
        if (current == physical || __ClassRank(rangeClass) > __ClassRank(classificationOut->Class)) {
            classificationOut->Class = rangeClass;
            __DescribeRange(&range, classificationOut);
        }
    }
    return OS_EOK;
}

oserr_t
ArchFirmwareFindMemoryEntry(
    _In_  uint64_t                    base,
    _In_  uint64_t                    last,
    _Out_ FirmwareMemoryEntry_t* entryOut)
{
    const struct VBootMemoryEntry* found = NULL;
    uint64_t                       foundBase = 0;
    uint64_t                       foundLast = 0;

    if (g_savedMapState == __MemoryMapNotSaved) {
        return OS_ENOTSUPPORTED;
    }
    if (g_savedMapState != __MemoryMapSaved) {
        return OS_EINCOMPLETE;
    }

    // The map is not sorted, so every entry is checked. No saved entry has a
    // length of 0.
    for (uint32_t i = 0; i < g_savedEntryCount; i++) {
        const struct VBootMemoryEntry* entry = &g_savedEntries[i];
        uint64_t                       entryBase = entry->PhysicalBase;
        uint64_t                       entryLast = UINT64_MAX;

        // An entry that would run past the last address ends there.
        if (entry->Length - 1 < UINT64_MAX - entryBase) {
            entryLast = entryBase + entry->Length - 1;
        }
        if (entryLast < base || entryBase > last) {
            continue;
        }

        entryBase = entryBase < base ? base : entryBase;
        entryLast = entryLast > last ? last : entryLast;
        if (found == NULL || entryBase < foundBase) {
            found = entry;
            foundBase = entryBase;
            foundLast = entryLast;
        }
    }

    if (found == NULL) {
        return OS_ENOENT;
    }
    entryOut->Base = foundBase;
    entryOut->Last = foundLast;
    entryOut->Type = (unsigned int)found->Type;
    return OS_EOK;
}
