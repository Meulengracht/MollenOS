/**
 * Copyright 2017, Philip Meulengracht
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
 * AArch64 classification of physical ranges (ArchFirmwareClassifyMemory),
 * for ACPICA's mappings, FirmwareMemoryMap and the RAM check of
 * RegisterSystemDeviceIo. Built on every AArch64 platform, as the device I/O
 * check needs it on the Raspberry Pi too. It reads the page tables and the
 * saved memory map and nothing that is ACPI specific.
 *
 * ArchFirmwareFindMemoryEntry finds the entries of the saved memory map.
 */

#include <arch/firmware.h>
#include <arch/mmu.h>
#include <debug.h>
#include <memoryspace.h>
#include <arm64/boot-memory.h>
#include <arm64/memory.h>

/**
 * How one range of a range may be mapped, from its memory map entry
 * (__ClassifyRange). Each kind except __RangeRefused gives one class and one
 * set of MAPPING_* flags (__ClassifyFromMemoryMap).
 */
enum __RangeKind {
    // Reserved memory that the map gives as write-back. Mapped as cached
    // Normal memory.
    __RangeCachedNormal,
    // Reserved memory that the map gives as write-combining or write-through.
    // Mapped as non-cached Normal memory.
    __RangeUncachedNormal,
    // Device registers. Mapped as Device memory, with the flags that
    // Arm64MapDevice uses.
    __RangeDevice,
    // Anything else. The range is not mapped.
    __RangeRefused
};

/**
 * @brief Gives the kind of one range of a range that the page tables do not
 * hold as RAM.
 *
 * Firmware lists DRAM that it shares with AML (through a SystemMemory
 * operation region) as Reserved. The attribute bits of the entry give the
 * cache setting of that memory, and firmware code that shares the memory
 * uses that setting. So the kernel maps it with the same setting. A different
 * setting would give two mappings of the same RAM with different cache
 * settings, and a read through one of them could return stale data.
 *
 * Device registers get a Device mapping. UEFI firmware leaves most of them
 * out of the map. The ones it lists are MMIO entries, usually with only the
 * UC bit set, and the loader passes MMIO on as Reserved. So the kind is
 * __RangeDevice for a range the map does not list, and for a Reserved entry
 * with only the UC bit or with none of the UC, WC, WT and WB bits. Linux on
 * arm64 uses the same rule (acpi_os_ioremap).
 *
 * Refused: entries marked read-protected (RP) or NO_MAP, and entries of any
 * type other than Reserved. The page tables hold those other types as RAM
 * unless they are NO_MAP, so reaching here with one means the map and the
 * page tables disagree.
 *
 * @param range A range from Arm64BootMemoryFirstMatch.
 * @return The kind of the range.
 */
static enum __RangeKind
__ClassifyRange(
    _In_ const struct Arm64BootMemoryRange* range)
{
    if (range->Listing == Arm64BootMemoryVisibilityNone) {
        return __RangeDevice;
    }

    if (range->Attributes & (VBOOT_MEMORY_RP | VBOOT_MEMORY_NO_MAP)) {
        return __RangeRefused;
    }

    if (range->Type != VBootMemoryType_Reserved) {
        return __RangeRefused;
    }

    // An entry can list more than one setting. AArch64 UEFI firmware maps
    // memory that allows write-back as write-back, so WB is checked first.
    if (range->Attributes & VBOOT_MEMORY_WB) {
        return __RangeCachedNormal;
    }
    if (range->Attributes & (VBOOT_MEMORY_WC | VBOOT_MEMORY_WT)) {
        return __RangeUncachedNormal;
    }

    // Only UC, or no cache bits at all. These are device registers.
    return __RangeDevice;
}

/**
 * @brief Logs why a range was refused, with the range that caused it.
 *
 * Writes one line. The ACPICA error that follows only says that the mapping
 * failed, so this line must say why.
 *
 * @param physical The page-aligned start of the refused range.
 * @param length   The page-aligned length of the refused range.
 * @param range    The range that caused the refusal. For a listed range its
 *                 entry type and attribute word are printed.
 * @param reason   Short text printed after the range address, such as
 *                 "can't be mapped".
 */
static void
__WarnRefused(
    _In_ uint64_t                           physical,
    _In_ size_t                             length,
    _In_ const struct Arm64BootMemoryRange* range,
    _In_ const char*                        reason)
{
    // An unlisted range is device registers. It is only refused when an
    // earlier range of the range has another kind.
    if (range->Listing == Arm64BootMemoryVisibilityNone) {
        WARNING("ArchFirmwareClassifyMemory: refused 0x%llx (0x%llx bytes), 0x%llx %s (not in the memory map)",
                physical, (uint64_t)length, range->Start, reason);
        return;
    }
    WARNING("ArchFirmwareClassifyMemory: refused 0x%llx (0x%llx bytes), 0x%llx %s (type %u, attributes 0x%llx)",
            physical, (uint64_t)length, range->Start, reason, range->Type, range->Attributes);
}

/**
 * @brief Copies the memory map entry of a range into a classification.
 *
 * @param range             A range from Arm64BootMemoryFirstMatch.
 * @param classificationOut Receives Listing and the entry fields. A range
 *                          that no entry lists gives FirmwareMemoryVisibilityNone.
 */
static void
__DescribeRange(
    _In_  const struct Arm64BootMemoryRange*   range,
    _Out_ FirmwareMemoryClassification_t* classificationOut)
{
    if (range->Listing == Arm64BootMemoryVisibilityNone) {
        classificationOut->Listing         = FirmwareMemoryVisibilityNone;
        classificationOut->EntryAddress    = 0;
        classificationOut->EntryType       = 0;
        classificationOut->EntryAttributes = 0;
        return;
    }

    classificationOut->Listing         = FirmwareMemoryVisibilityMemoryMap;
    classificationOut->EntryAddress    = range->Start;
    classificationOut->EntryType       = (unsigned int)range->Type;
    classificationOut->EntryAttributes = range->Attributes;
}

/**
 * @brief Classifies a range that the page tables do not hold as RAM, from
 * the saved memory map.
 *
 * The range is walked range by range (Arm64BootMemoryFirstMatch), and each
 * range gets a kind from __ClassifyRange. Every range must get the same kind,
 * as one mapping has one memory type. So write-back DRAM next to device
 * registers is refused. A Device mapping of that DRAM would conflict with the
 * cache setting firmware uses for it, and a Normal mapping of the registers
 * would let the CPU read them speculatively. Touching entries of the same
 * kind are fine, and a gap in the map counts as the same kind as a touching
 * Reserved entry with only the UC bit. The UEFI loader does not merge
 * entries, and ACPICA maps up to a page from an unaligned address, so a range
 * can run into the next entry.
 *
 * Reserved entries that allow caching are firmware RAM
 * (FirmwareMemoryClassFirmwareRam). Device registers are
 * FirmwareMemoryClassDevice. The first range is reported as the entry that
 * decided the class. Each refusal logs one warning and reports the range
 * that caused it.
 *
 * @param physical          Page-aligned physical start address.
 * @param length            Page-aligned length. physical + length does not
 *                          overflow.
 * @param classificationOut Receives the class and MappingFlags 0 (cached
 *                          Normal memory), MAPPING_NOCACHE (non-cached Normal
 *                          memory) or MAPPING_DEVICE | MAPPING_NOCACHE
 *                          (Device memory). On refusal only the entry fields
 *                          are set.
 * @return OS_EOK, or OS_ENOTSUPPORTED if the range is refused.
 */
static oserr_t
__ClassifyFromMemoryMap(
    _In_  uint64_t                             physical,
    _In_  size_t                               length,
    _Out_ FirmwareMemoryClassification_t* classificationOut)
{
    struct Arm64BootMemoryRange range;
    enum __RangeKind            kind = __RangeRefused;
    uint64_t                    end = physical + length;
    oserr_t                     status;

    for (uint64_t current = physical; current < end; current = range.End) {
        enum __RangeKind rangeKind;

        // Fails with OS_ENOENT before the map is saved. The range is then
        // refused, as it was before the map was read here.
        status = Arm64BootMemoryFirstMatch(current, end, &range);
        if (status != OS_EOK) {
            WARNING("ArchFirmwareClassifyMemory: refused 0x%llx (0x%llx bytes), memory map lookup failed: %u",
                    physical, (uint64_t)length, status);
            classificationOut->Listing = FirmwareMemoryVisibilityNone;
            return OS_ENOTSUPPORTED;
        }

        rangeKind = __ClassifyRange(&range);
        if (rangeKind == __RangeRefused) {
            __WarnRefused(physical, length, &range, "can't be mapped");
            __DescribeRange(&range, classificationOut);
            return OS_ENOTSUPPORTED;
        }

        // The first range decides the kind of the whole range.
        if (current == physical) {
            kind = rangeKind;
            __DescribeRange(&range, classificationOut);
        }

        if (rangeKind != kind) {
            __WarnRefused(physical, length, &range, "has another memory type");
            __DescribeRange(&range, classificationOut);
            return OS_ENOTSUPPORTED;
        }
    }

    switch (kind) {
        case __RangeCachedNormal:
            classificationOut->Class = FirmwareMemoryClassFirmwareRam;
            classificationOut->MappingFlags = 0;
            return OS_EOK;
        case __RangeUncachedNormal:
            classificationOut->Class = FirmwareMemoryClassFirmwareRam;
            classificationOut->MappingFlags = MAPPING_NOCACHE;
            return OS_EOK;
        case __RangeDevice:
            // The cache flags Arm64MapDevice uses. The OSL adds MAPPING_COMMIT
            // and MAPPING_PERSISTENT, which gives the same flags, so AML and a
            // driver that map the same registers get the same memory type.
            classificationOut->Class = FirmwareMemoryClassDevice;
            classificationOut->MappingFlags = MAPPING_DEVICE | MAPPING_NOCACHE;
            return OS_EOK;
        case __RangeRefused:
            break;
    }

    // Not reached. The loop runs at least once, as length is not zero, and
    // it returns on the first refused range.
    return OS_ENOTSUPPORTED;
}

/**
 * @brief Tells whether a range that the page tables hold as RAM is firmware
 * RAM or RAM of the kernel.
 *
 * The page tables hold every RAM entry of the memory map that is not NO_MAP.
 * Only ACPI (ACPI reclaim, the tables) and NVS entries are firmware RAM. Each
 * other type is RAM of the kernel: Available and DevicePool RAM is handed
 * out, and Firmware and Reclaim RAM holds the kernel, its stack and what the
 * loader left for it. A range with any range of kernel RAM is kernel RAM, and
 * that range is reported. So is a range the memory map can't be read for, or
 * a range the map does not list, which would mean that the map and the page
 * tables disagree.
 *
 * Only the class and the entry fields are set. The mapping flags come from
 * the page tables.
 *
 * @param physical          Page-aligned physical start address.
 * @param length            Page-aligned length. physical + length does not
 *                          overflow.
 * @param classificationOut Receives Class, Listing and the entry fields.
 */
static void
__ClassifyRam(
    _In_  uint64_t                             physical,
    _In_  size_t                               length,
    _Out_ FirmwareMemoryClassification_t* classificationOut)
{
    struct Arm64BootMemoryRange range;
    uint64_t                    end = physical + length;
    oserr_t                     status;

    for (uint64_t current = physical; current < end; current = range.End) {
        // Before the map is saved nothing is known about the RAM, so it is
        // counted as kernel RAM. The page tables already gave the flags.
        status = Arm64BootMemoryFirstMatch(current, end, &range);
        if (status != OS_EOK) {
            classificationOut->Class   = FirmwareMemoryClassKernelRam;
            classificationOut->Listing = FirmwareMemoryVisibilityNone;
            return;
        }

        // The first range is reported unless a later range is kernel RAM.
        if (current == physical) {
            __DescribeRange(&range, classificationOut);
        }

        if (range.Listing == Arm64BootMemoryVisibilityNone ||
            (range.Type != VBootMemoryType_ACPI && range.Type != VBootMemoryType_NVS)) {
            classificationOut->Class = FirmwareMemoryClassKernelRam;
            __DescribeRange(&range, classificationOut);
            return;
        }
    }
    classificationOut->Class = FirmwareMemoryClassFirmwareRam;
}

/**
 * The AArch64 rule. The page tables are asked first (Arm64GetRangeContent),
 * as the boot identity window holds all RAM:
 * - Cached RAM is mapped cached, and the device pool (uncached RAM) is mapped
 *   with MAPPING_NOCACHE, the settings the kernel already uses for it. The
 *   memory map then tells firmware RAM from kernel RAM (__ClassifyRam).
 * - A range that mixes kinds or holds a Device mapping (Arm64RangeOther) is
 *   refused.
 * - A range with no RAM (Arm64RangeNoRam) is looked up in the saved memory
 *   map (__ClassifyFromMemoryMap). Firmware DRAM listed as Reserved gets the
 *   cache setting of its entry. Device registers, which the map does not list
 *   or lists with only the UC bit, get a Device mapping.
 */
oserr_t
ArchFirmwareClassifyMemory(
    _In_  uint64_t                             physical,
    _In_  size_t                               length,
    _Out_ FirmwareMemoryClassification_t* classificationOut)
{
    enum Arm64RangeContent content;
    oserr_t                status;

    // The page tables tell what the range holds. The boot identity window
    // holds all RAM (Arm64GetRangeContent).
    classificationOut->Listing = FirmwareMemoryVisibilityNone;
    status = Arm64GetRangeContent(physical, length, &content);
    if (status != OS_EOK) {
        ERROR("ArchFirmwareClassifyMemory: checking 0x%llx (0x%llx bytes) failed: %u",
              physical, (uint64_t)length, status);
        return status;
    }

    // The new mapping must use the same cache settings as the kernel uses for
    // the same RAM. The device pool is uncached Normal RAM, while firmware
    // tables are usually in cached (write-back) Normal RAM. One mapping can't
    // be both, so a range that mixes them is refused (Arm64RangeOther).
    switch (content) {
        case Arm64RangeCachedRam:
            __ClassifyRam(physical, length, classificationOut);
            classificationOut->MappingFlags = 0;
            return OS_EOK;
        case Arm64RangeUncachedRam:
            __ClassifyRam(physical, length, classificationOut);
            classificationOut->MappingFlags = MAPPING_NOCACHE;
            return OS_EOK;
        case Arm64RangeNoRam:
            return __ClassifyFromMemoryMap(physical, length, classificationOut);
        case Arm64RangeOther:
            return OS_ENOTSUPPORTED;
    }

    // Not reached for any value of enum Arm64RangeContent.
    return OS_ENOTSUPPORTED;
}

oserr_t
ArchFirmwareFindMemoryEntry(
    _In_  uint64_t                    base,
    _In_  uint64_t                    last,
    _Out_ FirmwareMemoryEntry_t* entryOut)
{
    struct Arm64BootMemoryRange range;
    uint64_t                    current = base;
    uint64_t                    end = last == UINT64_MAX ? last : last + 1;
    oserr_t                     status;

    // The lookup takes the end of the range, which must fit in 64 bits. So the
    // very last address is not searched. No entry of a valid map holds it.
    while (current < end) {
        // OS_ENOENT means here that no map was saved. The caller would read it
        // as a range without entries.
        status = Arm64BootMemoryFirstMatch(current, end, &range);
        if (status == OS_ENOENT) {
            return OS_ENOTSUPPORTED;
        }
        if (status != OS_EOK) {
            return status;
        }

        if (range.Listing == Arm64BootMemoryVisibilityMemoryMap) {
            entryOut->Base = range.Start;
            entryOut->Last = range.End - 1;
            entryOut->Type = (unsigned int)range.Type;
            return OS_EOK;
        }
        current = range.End;
    }
    return OS_ENOENT;
}
