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

#ifndef __VALI_ARM64_MEMORY_H__
#define __VALI_ARM64_MEMORY_H__

#include <arm64/layout.h>
#include <arch/aarch64/arch.h>
#include <arm64/abi.h>
#include <arm64/cpu.h>
#include <os/osdefs.h>
#include <vboot/vboot.h>

// Four-level, 4 KiB translation tables have 512 entries and consume nine
// address bits per level, starting at bit 39 in the level-zero table.
#define ARM64_TABLE_ENTRIES      512U
#define ARM64_TABLE_INDEX_MASK   (ARM64_TABLE_ENTRIES - 1U)
#define ARM64_TABLE_LEVEL_BITS   9U
#define ARM64_TABLE_ROOT_SHIFT   39U
#define ARM64_TABLE_PAGE_LEVEL   3U
#define ARM64_TABLE_BLOCK_LEVEL  2U
#define ARM64_BLOCK_SIZE         0x200000ULL
#define ARM64_BOOT_TABLE_COUNT   256U

// Slots of the root (level 0) table of a TTBR0 address space. One root slot
// covers 512 GiB (2^39 bytes) of addresses. The slots below
// ARM64_USER_ROOT_SLOT hold the boot identity window, which every address
// space shares. ARM64_USER_ROOT_SLOT is the slot of the user code base
// (MEMORY_LOCATION_RING3_CODE in arch.h), and holds the process branch for
// user code and heap. The slots from there up to ARM64_THREAD_ROOT_SLOT are
// user slots. ARM64_THREAD_ROOT_SLOT, the last slot, holds the thread-local
// range, which is private to each thread. memory.c checks the layout with
// static asserts.
#define ARM64_ROOT_SLOT_SIZE     (1ULL << ARM64_TABLE_ROOT_SHIFT)
#define ARM64_USER_ROOT_SLOT     ((unsigned int)(MEMORY_LOCATION_RING3_CODE >> ARM64_TABLE_ROOT_SHIFT))
#define ARM64_THREAD_ROOT_SLOT   (ARM64_TABLE_ENTRIES - 1U)

// Descriptor bits [47:12] hold the physical address. Bits [1:0] distinguish
// invalid, block (01), and next-table/final-page (11) entries.
#define TABLE_ADDRESS           0x0000fffffffff000ULL
#define TABLE_VALID             1ULL
#define TABLE_NEXT              3ULL
#define TABLE_TYPE_MASK         3ULL
#define TABLE_PAGE_BIT          2ULL

// AF marks an accessed page. SH=11 selects inner-shareable memory. AP bit 6
// permits EL0 access and AP bit 7 makes the page read-only.
#define PAGE_ACCESS             (1ULL << 10)
#define PAGE_INNER_SHAREABLE    (3ULL << 8)
#define PAGE_USER               (1ULL << 6)
#define PAGE_READONLY           (1ULL << 7)

// AttrIndx[4:2] selects MAIR slot 0 (normal WBWA), 1 (Device-nGnRnE), or
// 2 (normal non-cacheable RAM). Keep these indexes paired with ARM64_MAIR.
#define PAGE_DEVICE             (1ULL << 2)
#define PAGE_NORMAL_NOCACHE     (2ULL << 2)
#define PAGE_MEMORY_TYPE        (7ULL << 2)

// PXN/UXN prohibit privileged/user instruction fetches, respectively.
#define PAGE_PXN                (1ULL << 53)
#define PAGE_UXN                (1ULL << 54)

// Software descriptor bits track reservations, persistent mappings, traps and
// inherited tables. These bits do not enable hardware access.
#define PAGE_RESERVED           (1ULL << 55)
#define PAGE_PERSISTENT         (1ULL << 56)
#define PAGE_TRAP               (1ULL << 57)
#define TABLE_INHERITED         (1ULL << 58)

// ID_AA64MMFR0_EL1: TGran4[31:28]=0xf rejects 4 KiB pages. PARange[2:0]
// is copied to TCR_EL1.IPS[34:32] to select the implemented physical width.
#define ARM64_MMFR0_GRANULE_SHIFT 28U
#define ARM64_MMFR0_NO_GRANULE    0xfU
#define ARM64_MMFR0_PA_MASK       7ULL
#define ARM64_TCR_PA_SHIFT        32U

// T0SZ/T1SZ=16 provide 48-bit virtual addresses. Both table walks use
// inner-shareable WBWA memory. TG0=00 and TG1=10 select 4 KiB granules.
#define ARM64_TCR_VA_SIZE        (16ULL | (16ULL << 16))
#define ARM64_TCR_SHAREABLE      ((3ULL << 12) | (3ULL << 28))
#define ARM64_TCR_WALK_CACHE     ((1ULL << 8) | (1ULL << 10) | (1ULL << 24) | (1ULL << 26))
#define ARM64_TCR_GRANULE        (2ULL << 30)

// MAIR slots 0/1/2: normal WBWA (0xff), Device-nGnRnE (0x00), normal NC (0x44).
#define ARM64_MAIR               0x4400ffULL

// TTBR0 uses the low 48-bit VA range. Bit 63 selects the upper TTBR1 range.
#define ARM64_VIRTUAL_ADDRESS_BITS 48U
#define ARM64_ADDRESS_HIGH_BIT     63U

// Physical allocation limits for legacy 24-bit, low 31-bit, and 32-bit DMA.
#define ARM64_MEMORY_MASK_LOW    0x7fffffffULL
#define ARM64_MEMORY_MASK_32     0xffffffffULL

/**
 * @brief Creates the initial memory mappings and enables translation and caches.
 *
 * Called on the boot CPU before shared kernel initialization uses atomic
 * operations. Maps the loader's usable memory inside the boot identity window
 * (below ARM64_BOOT_IDENTITY_LIMIT) at its physical addresses, and prepares a
 * separate table for shared kernel mappings. This gives RAM the
 * normal memory settings required by atomic operations.
 *
 * @param boot Loader-provided boot information containing the physical memory map.
 * @return OS_EOK on success, or an error if the CPU's page size is unsupported,
 *         the memory ranges cannot be mapped, or translation tables cannot be created.
 */
__EXTERN oserr_t
Arm64BootMemoryInitialize(
    _In_ struct VBoot* boot);

/**
 * @brief Makes the boot memory tables visible to a CPU that is about to start.
 *
 * Cleans both the identity and shared-kernel table trees, then waits for that
 * work to complete. Called after boot translation setup and before secondary
 * startup, while the tables being published remain stable.
 */
__EXTERN void
Arm64PrepareSecondaryMemory(void);

/**
 * What a page-aligned physical range holds, as Arm64GetRangeContent tells it.
 * The two users act on it like this:
 * - Arm64MapDevice maps the range as Device memory only for Arm64RangeNoRam.
 * - ArchFirmwareClassifyMemory maps Arm64RangeCachedRam with cached settings
 *   and Arm64RangeUncachedRam with MAPPING_NOCACHE. For Arm64RangeNoRam it
 *   reads the loader's memory map (memory/firmware-memory.c). Firmware memory listed as
 *   Reserved gets the cache setting of its entry, and device registers get
 *   the same Device mapping as Arm64MapDevice gives them. It refuses
 *   Arm64RangeOther.
 */
enum Arm64RangeContent {
    // No page of the range is RAM. It may be device registers, or nothing.
    Arm64RangeNoRam,
    // Every page of the range is RAM that the kernel maps cached.
    Arm64RangeCachedRam,
    // Every page of the range is RAM that the kernel maps uncached. Only
    // device pool entries are mapped this way.
    Arm64RangeUncachedRam,
    // Anything else: a range that mixes these kinds, such as cached and
    // uncached RAM, a range that is only partly RAM, or a range that holds a
    // Device mapping.
    Arm64RangeOther
};

/**
 * @brief Tells what a page-aligned physical range holds.
 *
 * The answer comes from the system space page tables, for every page. The
 * boot map identity maps all RAM, so each page is looked up at the address
 * Arm64RamKernelAddress gives for it. A page with no mapping is not RAM, and
 * a mapped page is RAM with the cache setting of its mapping. The page tables
 * show the device pool as uncached, which the loader's memory map can't. A
 * page at or above ARM64_BOOT_IDENTITY_LIMIT is never RAM, and is not looked
 * up, as its address would be a user address. Memory initialization must have
 * completed. Takes the page table lock for each page. Lives in device.c,
 * next to Arm64MapDevice, so host tests can link it.
 *
 * @param physical   Physical start address. Must be page aligned.
 * @param length     Range size in bytes. Must be a nonzero multiple of the
 *                   page size, and physical + length must not overflow.
 * @param contentOut Receives what the range holds.
 * @return OS_EOK, OS_EINVALPARAMS for an empty, unaligned or overflowing
 *         range, or an error from reading the page tables. contentOut is not
 *         changed on failure.
 */
__EXTERN oserr_t
Arm64GetRangeContent(
    _In_  uint64_t                physical,
    _In_  uint64_t                length,
    _Out_ enum Arm64RangeContent* contentOut);

/**
 * @brief Maps physical device registers so the kernel can access them.
 *
 * Memory initialization must have completed. A range that holds any RAM is
 * rejected, as the same RAM must never be mapped as both Normal and Device
 * memory. Arm64GetRangeContent decides that from the page tables, whose
 * identity window holds all RAM. The mapping is shared, persistent and uses
 * device memory settings, and it can't be accessed from user mode or
 * executed. All pages that contain the range are mapped, and the offset into
 * the first page is kept in the returned address.
 *
 * @param physical The physical address of the first device byte to access.
 * @param length The number of bytes in the device range to map.
 * @return The kernel virtual address of the first requested byte, or zero if
 *         the range can't be mapped.
 */
__EXTERN uintptr_t
Arm64MapDevice(
    _In_ uint64_t physical,
    _In_ uint64_t length);

#endif //!__VALI_ARM64_MEMORY_H__
