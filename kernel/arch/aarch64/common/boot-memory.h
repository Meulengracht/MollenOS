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

#ifndef __ARM64_BOOT_MEMORY_H__
#define __ARM64_BOOT_MEMORY_H__

#include <os/osdefs.h>
#include <vboot/vboot.h>

// Number of VBoot ranges that Arm64BootCacheRanges can report.
#define ARM64_BOOT_CACHE_RANGE_COUNT 7

/**
 * Cache operation to apply to a boot range before the data cache is enabled.
 * Invalidate drops cache lines without writing them to RAM. CleanInvalidate
 * first writes dirty lines to RAM and then drops them.
 */
enum Arm64BootCacheOperation {
    Arm64BootCacheInvalidate,
    Arm64BootCacheCleanInvalidate
};

// One physical range and the cache operation it needs.
struct Arm64BootCacheRange {
    uintptr_t                    Base;
    size_t                       Length;
    enum Arm64BootCacheOperation Operation;
};

/**
 * @brief Checks whether a boot memory entry may be mapped as Normal RAM.
 *
 * A Reserved entry tells us nothing about what is behind it. It may contain
 * device registers, and those must never be mapped as RAM, as the CPU could
 * then access them speculatively. NO_MAP keeps an entry out of the boot
 * identity map, even when it is known RAM.
 *
 * @param entry The entry to check. Its type must already be validated by
 *              Arm64ValidateBootMemory.
 * @return Nonzero if the entry is RAM that early translation setup may map.
 */
KERNELAPI int KERNELABI
Arm64BootMemoryIsRam(
    _In_ const struct VBootMemoryEntry* entry);

/**
 * @brief Verify that every byte of a range sits inside mapped firmware RAM.
 *
 * Used before early boot code reads a firmware blob such as the Device Tree.
 * A boot loader may split one contiguous blob across several back-to-back
 * VBootMemoryType_Firmware entries, so this walks across touching entries
 * until all bytes are covered. Entries marked NO_MAP and other memory types
 * do not count. Allocates no memory, takes no locks, and leaves the map
 * untouched.
 *
 * @param boot   Boot information whose memory map passed Arm64ValidateBootMemory.
 * @param base   Physical start address of the range to check.
 * @param length Range size in bytes. Zero returns false.
 * @param limit  Exclusive upper physical address limit (e.g. boot identity end).
 * @return true if every byte is covered by mapped Firmware entries below limit.
 */
KERNELAPI bool KERNELABI
Arm64BootMemoryRangeIsFirmware(
    _In_ const struct VBoot* boot,
    _In_ uint64_t            base,
    _In_ uint64_t            length,
    _In_ uint64_t            limit);

/**
 * @brief Validates the memory map from the loader before any page tables are
 * built.
 *
 * This runs with translation disabled, and does not allocate or take any locks.
 * The boot information and the memory map must be readable at their physical
 * addresses. The magic and version are checked first. Then each entry is
 * checked for a known type, a base and length that don't overflow, overlaps
 * with other entries, and conflicts once the ranges are rounded to pages.
 *
 * @param boot The boot information from the loader, at its physical address.
 * @param identityLimit The end (exclusive) of the boot identity map. All RAM
 *                      must be below this address.
 * @return OS_EOK if the map can be used, otherwise OS_ENOTSUPPORTED.
 */
KERNELAPI oserr_t KERNELABI
Arm64ValidateBootMemory(
    _In_ const struct VBoot* boot,
    _In_ uint64_t            identityLimit);

/**
 * @brief Lists the VBoot ranges whose cache lines must be dropped before the
 * boot CPU enables its data cache.
 *
 * Until the MMU is on, data reads and writes go straight to RAM. The cache can
 * still hold old lines for the same addresses, left there by firmware that ran
 * with its own caches on (for example EL3 firmware on Raspberry Pi). Once the
 * cache is on, the CPU and the table walker would use those old lines instead
 * of the values in RAM. The caller applies the reported operation to each
 * range while SCTLR_EL1.M is still clear.
 *
 * Invalidate is used for the VBoot descriptor, its memory map, the kernel
 * image and the boot stack. The kernel has already read or written all of
 * them with the cache off, so RAM holds the right values. The kernel image
 * also holds the boot page tables and the kernel globals.
 *
 * CleanInvalidate is used for the device tree, Phoenix and the ramdisk. The
 * kernel only reads them after the cache is on. A UEFI loader writes them with
 * its cache on and cleans by set/way, which may not reach a system cache, so a
 * dirty line there can still be the only up-to-date copy. The Raspberry Pi
 * loader writes them with the cache off, and any old lines it leaves are clean,
 * so writing them back changes nothing.
 *
 * Allocates nothing, takes no locks and does not touch the ranges.
 *
 * @param boot   Boot information that passed Arm64ValidateBootMemory.
 * @param ranges Receives the nonempty ranges in a fixed order: descriptor,
 *               memory map, kernel, stack, device tree, Phoenix, ramdisk.
 * @return The number of ranges written to ranges.
 */
KERNELAPI unsigned int KERNELABI
Arm64BootCacheRanges(
    _In_  const struct VBoot*        boot,
    _Out_ struct Arm64BootCacheRange ranges[ARM64_BOOT_CACHE_RANGE_COUNT]);

/**
 * Tells whether a range of a physical range lies inside a memory map entry.
 * NotListed means that no entry holds any byte of the range.
 */
enum Arm64BootMemoryVisibility {
    Arm64BootMemoryVisibilityNone,
    Arm64BootMemoryVisibilityMemoryMap
};

/**
 * One range of a physical range, as Arm64BootMemoryFirstMatch reports it.
 * Start and End are physical addresses, End is exclusive. When Listing is
 * Arm64BootMemoryVisibilityMemoryMap, Type and Attributes are copied unchanged from the
 * memory map entry that holds the piece. Attributes then holds the UEFI
 * attribute bits (VBOOT_MEMORY_*). When Listing is Arm64BootMemoryVisibilityNone,
 * Type is VBootMemoryType_Reserved and Attributes is 0, and neither means
 * anything.
 */
struct Arm64BootMemoryRange {
    uint64_t                       Start;
    uint64_t                       End;
    enum Arm64BootMemoryVisibility Listing;
    enum VBootMemoryType           Type;
    uint64_t                       Attributes;
};

/**
 * @brief Saves where the loader's memory map lies, so the map can be read
 * after boot.
 *
 * Only the map descriptor (address, entry count and entry size) is copied,
 * the entries are not. MachineMemoryInitialize clears the map fields in
 * GetMachine()->BootInformation once it has switched address spaces. Code
 * that reads the map after that (Arm64BootMemoryFirstMatch) uses the saved
 * descriptor instead. Arm64BootMemoryInitialize calls this once, right after
 * Arm64ValidateBootMemory accepts the map.
 *
 * The entries themselves stay readable for the kernel's lifetime. The map
 * lies in loader RAM that the map lists as Firmware (see the rule above
 * VBootMemory in vboot.h). The kernel never hands that RAM to the page
 * allocator, and the boot identity window keeps it mapped at its physical
 * address (Arm64RamKernelAddress).
 *
 * A map without entries is refused, and the descriptor saved earlier is then
 * kept. So saving the cleared boot information by mistake can't replace a
 * good map. Runs with translation disabled during boot, so it does not log.
 * Takes no locks and allocates nothing.
 *
 * @param boot Boot information whose memory map passed Arm64ValidateBootMemory.
 * @return OS_EOK when the descriptor was saved. OS_EINVALPARAMS if boot is
 *         NULL, the map has no entries or no address, or the entry size is
 *         wrong. Nothing is changed on failure.
 */
KERNELAPI oserr_t KERNELABI
Arm64BootMemorySaveMap(
    _In_ const struct VBoot* boot);

/**
 * @brief Finds the first piece of the physical range [base, end) and reports
 * what the saved memory map says about it.
 *
 * Reads the map that Arm64BootMemorySaveMap saved. There is no map
 * parameter, so a caller can't pass the boot information that
 * MachineMemoryInitialize has cleared.
 *
 * If a memory map entry holds base, the piece runs from base to the end of
 * that entry, or to end if the entry runs past it. The piece is then reported
 * with the type and attribute word of that entry. If no entry holds base, the
 * piece is the unlisted gap from base up to the lowest entry start that lies
 * inside the range, or up to end if no entry starts inside it.
 *
 * To walk a whole range, call this again with base set to the End of the
 * piece just returned, until End reaches end. Two pieces next to each other
 * may have the same type and attributes, as the map can split one region over
 * several entries. Whether the pieces can share one mapping is up to the
 * caller.
 *
 * The saved map passed Arm64ValidateBootMemory. The lookup relies on three
 * things that check guarantees. Entries never overlap, so at most one entry
 * holds base. Every entry has a nonzero length. No entry end overflows. The
 * check does not sort the map or require page alignment (only Available and
 * DevicePool entries must be page aligned), so the lookup handles entries in
 * any order and of any size. Each call walks the whole map, at most twice.
 *
 * Takes no locks, allocates nothing and does not write to the map. Invalid
 * input is logged. A lookup before the map is saved is not logged, the
 * caller decides what to report.
 *
 * @param base  Physical start address of the range.
 * @param end   Physical end address of the range (exclusive). Must be above base.
 * @param piece Receives the first piece of the range. Untouched on error.
 * @return OS_EOK when piece was filled. OS_ENOENT if no map has been saved
 *         yet. OS_EINVALPARAMS if piece is NULL, the range is empty or end is
 *         below base (for example after an overflow).
 */
KERNELAPI oserr_t KERNELABI
Arm64BootMemoryFirstMatch(
    _In_  uint64_t                     base,
    _In_  uint64_t                     end,
    _Out_ struct Arm64BootMemoryRange* piece);

#endif //!__ARM64_BOOT_MEMORY_H__
