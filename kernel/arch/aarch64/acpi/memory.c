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
 */

#include <arch/acpi.h>
#include <debug.h>
#include <memoryspace.h>
#include "../common/boot-memory.h"
#include "../common/private.h"

/**
 * How one piece of a range may be mapped, from its memory map entry
 * (__ClassifyPiece). Each kind except __PieceRefused gives one set of
 * MAPPING_* flags (__FlagsFromMemoryMap).
 */
enum __PieceKind {
    // Reserved memory that the map gives as write-back. Mapped as cached
    // Normal memory.
    __PieceCachedNormal,
    // Reserved memory that the map gives as write-combining or write-through.
    // Mapped as non-cached Normal memory.
    __PieceUncachedNormal,
    // Device registers. Mapped as Device memory, with the flags that
    // Arm64MapDevice uses.
    __PieceDevice,
    // Anything else. The range is not mapped.
    __PieceRefused
};

/**
 * @brief Gives the kind of one piece of a range that the page tables do not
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
 * __PieceDevice for a piece the map does not list, and for a Reserved entry
 * with only the UC bit or with none of the UC, WC, WT and WB bits. Linux on
 * arm64 uses the same rule (acpi_os_ioremap).
 *
 * Refused: entries marked read-protected (RP) or NO_MAP, and entries of any
 * type other than Reserved. The page tables hold those other types as RAM
 * unless they are NO_MAP, so reaching here with one means the map and the
 * page tables disagree.
 *
 * @param piece A piece from Arm64BootMemoryFirstMatch.
 * @return The kind of the piece.
 */
static enum __PieceKind
__ClassifyPiece(
    _In_ const struct Arm64BootMemoryRange* piece)
{
    if (piece->Listing == Arm64BootMemoryVisibilityNone) {
        return __PieceDevice;
    }
    if (piece->Attributes & (VBOOT_MEMORY_RP | VBOOT_MEMORY_NO_MAP)) {
        return __PieceRefused;
    }
    if (piece->Type != VBootMemoryType_Reserved) {
        return __PieceRefused;
    }

    // An entry can list more than one setting. AArch64 UEFI firmware maps
    // memory that allows write-back as write-back, so WB is checked first.
    if (piece->Attributes & VBOOT_MEMORY_WB) {
        return __PieceCachedNormal;
    }
    if (piece->Attributes & (VBOOT_MEMORY_WC | VBOOT_MEMORY_WT)) {
        return __PieceUncachedNormal;
    }

    // Only UC, or no cache bits at all. These are device registers.
    return __PieceDevice;
}

/**
 * @brief Logs why a range was refused, with the piece that caused it.
 *
 * Writes one line. The ACPICA error that follows only says that the mapping
 * failed, so this line must say why.
 *
 * @param physical The page-aligned start of the refused range.
 * @param length   The page-aligned length of the refused range.
 * @param piece    The piece that caused the refusal. For a listed piece its
 *                 entry type and attribute word are printed.
 * @param reason   Short text printed after the piece address, such as
 *                 "can't be mapped".
 */
static void
__WarnRefused(
    _In_ uint64_t                           physical,
    _In_ size_t                             length,
    _In_ const struct Arm64BootMemoryRange* piece,
    _In_ const char*                        reason)
{
    // An unlisted piece is device registers. It is only refused when an
    // earlier piece of the range has another kind.
    if (piece->Listing == Arm64BootMemoryVisibilityNone) {
        WARNING("ArchAcpiGetMappingFlags: refused 0x%llx (0x%llx bytes), 0x%llx %s (not in the memory map)",
                physical, (uint64_t)length, piece->Start, reason);
        return;
    }
    WARNING("ArchAcpiGetMappingFlags: refused 0x%llx (0x%llx bytes), 0x%llx %s (type %u, attributes 0x%llx)",
            physical, (uint64_t)length, piece->Start, reason, piece->Type, piece->Attributes);
}

/**
 * @brief Selects the cache and device flags for a range that the page tables
 * do not hold as RAM, from the saved memory map.
 *
 * The range is walked piece by piece (Arm64BootMemoryFirstMatch), and each
 * piece gets a kind from __ClassifyPiece. Every piece must get the same kind,
 * as one mapping has one memory type. So write-back DRAM next to device
 * registers is refused. A Device mapping of that DRAM would conflict with the
 * cache setting firmware uses for it, and a Normal mapping of the registers
 * would let the CPU read them speculatively. Touching entries of the same
 * kind are fine, and a gap in the map counts as the same kind as a touching
 * Reserved entry with only the UC bit. The UEFI loader does not merge
 * entries, and ACPICA maps up to a page from an unaligned address, so a range
 * can run into the next entry.
 *
 * Each refusal logs one warning.
 *
 * @param physical Page-aligned physical start address.
 * @param length   Page-aligned length. physical + length does not overflow.
 * @param flags    Receives 0 (cached Normal memory), MAPPING_NOCACHE
 *                 (non-cached Normal memory) or MAPPING_DEVICE |
 *                 MAPPING_NOCACHE (Device memory). Untouched on failure.
 * @return OS_EOK, or OS_ENOTSUPPORTED if the range is refused.
 */
static oserr_t
__FlagsFromMemoryMap(
    _In_  uint64_t      physical,
    _In_  size_t        length,
    _Out_ unsigned int* flags)
{
    struct Arm64BootMemoryRange piece;
    enum __PieceKind            rangeKind = __PieceRefused;
    enum __PieceKind            pieceKind;
    uint64_t                    end = physical + length;
    oserr_t                     status;

    for (uint64_t current = physical; current < end; current = piece.End) {
        // Fails with OS_ENOENT before the map is saved. The range is then
        // refused, as it was before the map was read here.
        status = Arm64BootMemoryFirstMatch(current, end, &piece);
        if (status != OS_EOK) {
            WARNING("ArchAcpiGetMappingFlags: refused 0x%llx (0x%llx bytes), memory map lookup failed: %u",
                    physical, (uint64_t)length, status);
            return OS_ENOTSUPPORTED;
        }

        pieceKind = __ClassifyPiece(&piece);
        if (pieceKind == __PieceRefused) {
            __WarnRefused(physical, length, &piece, "can't be mapped");
            return OS_ENOTSUPPORTED;
        }

        // The first piece decides the kind of the whole range.
        if (current == physical) {
            rangeKind = pieceKind;
        }
        if (pieceKind != rangeKind) {
            __WarnRefused(physical, length, &piece, "has another memory type");
            return OS_ENOTSUPPORTED;
        }
    }

    switch (rangeKind) {
        case __PieceCachedNormal:
            *flags = 0;
            return OS_EOK;
        case __PieceUncachedNormal:
            *flags = MAPPING_NOCACHE;
            return OS_EOK;
        case __PieceDevice:
            // The cache flags Arm64MapDevice uses. The OSL adds MAPPING_COMMIT
            // and MAPPING_PERSISTENT, which gives the same flags, so AML and a
            // driver that map the same registers get the same memory type.
            *flags = MAPPING_DEVICE | MAPPING_NOCACHE;
            return OS_EOK;
        case __PieceRefused:
            break;
    }

    // Not reached. The loop runs at least once, as length is not zero, and
    // it returns on the first refused piece.
    return OS_ENOTSUPPORTED;
}

/**
 * The AArch64 rule. The page tables are asked first (Arm64GetRangeContent),
 * as the boot identity window holds all RAM:
 * - Cached RAM is mapped cached, and the device pool (uncached RAM) is mapped
 *   with MAPPING_NOCACHE, the settings the kernel already uses for it.
 * - A range that mixes kinds or holds a Device mapping (Arm64RangeOther) is
 *   refused.
 * - A range with no RAM (Arm64RangeNoRam) is looked up in the saved memory
 *   map (__FlagsFromMemoryMap). Firmware DRAM listed as Reserved gets the
 *   cache setting of its entry. Device registers, which the map does not list
 *   or lists with only the UC bit, get a Device mapping.
 */
oserr_t
ArchAcpiGetMappingFlags(
    _In_  uint64_t      physical,
    _In_  size_t        length,
    _Out_ unsigned int* flags)
{
    enum Arm64RangeContent content;
    oserr_t                status;

    // The page tables tell what the range holds. The boot identity window
    // holds all RAM (Arm64GetRangeContent).
    status = Arm64GetRangeContent(physical, length, &content);
    if (status != OS_EOK) {
        ERROR("ArchAcpiGetMappingFlags: checking 0x%llx (0x%llx bytes) failed: %u",
              physical, (uint64_t)length, status);
        return status;
    }

    // The new mapping must use the same cache settings as the kernel uses for
    // the same RAM. The device pool is uncached Normal RAM, while firmware
    // tables are usually in cached (write-back) Normal RAM. One OSL mapping
    // can't be both, so a range that mixes them is refused (Arm64RangeOther).
    switch (content) {
        case Arm64RangeCachedRam:
            *flags = 0;
            return OS_EOK;
        case Arm64RangeUncachedRam:
            *flags = MAPPING_NOCACHE;
            return OS_EOK;
        case Arm64RangeNoRam:
            return __FlagsFromMemoryMap(physical, length, flags);
        case Arm64RangeOther:
            return OS_ENOTSUPPORTED;
    }

    // Not reached for any value of enum Arm64RangeContent.
    return OS_ENOTSUPPORTED;
}
