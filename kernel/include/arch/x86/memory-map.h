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
 * The x86 copy of the boot memory map. ArchFirmwareClassifyMemory
 * and ArchFirmwareFindMemoryEntry (components/memory-map.c) look physical
 * ranges up in it after boot.
 */

#ifndef __X86_MEMORY_MAP_H__
#define __X86_MEMORY_MAP_H__

#include <os/osdefs.h>
#include <vboot/vboot.h>

// The most memory map entries the x86 kernel keeps after boot. The table is
// 9 KiB (36 bytes per entry) inside the kernel image. The BIOS loader's map
// fits one page at 0x9000, which holds at most 113 entries. The UEFI loader
// merges neighbours of the same type and attributes, and QEMU's OVMF gives
// fewer than 100 entries.
#define X86_MEMORY_MAP_CAPACITY 256

// The end of physical page 0 (0x0 to 0xFFF). On a BIOS machine it holds the
// real mode interrupt vector table and the BIOS data area (0x400 to 0x4FF),
// which older AML reads. The kernel never puts boot memory there and never
// gives the page to the page allocator (FirstAllocatableAddress in
// MmuGetMemoryConfiguration), and ArchFirmwareClassifyMemory answers firmware
// RAM for it, so deviced can map it for AML. On a UEFI machine the page may
// be plain RAM. It is kept back all the same.
#define X86_FIRMWARE_PAGE_END   0x1000ULL

/**
 * @brief Copies the loader's memory map into the kernel, so physical ranges
 * can be looked up in it after boot.
 *
 * The kernel can't read the loader's map after it switches to its own page
 * tables. The BIOS loader keeps the map at 0x9000 and the UEFI loader in
 * loader data, and the kernel maps neither. So the entries are copied into a
 * table inside the kernel image, which is mapped before and after the switch.
 * Must be called while the loader's page tables are still in use.
 *
 * At most X86_MEMORY_MAP_CAPACITY entries are kept, and entries with a length
 * of 0 are skipped. All entries that are not Reserved are copied first, and
 * Reserved entries after them while there is room. A Reserved entry that is
 * left out changes no class, as a range the map does not list gets the same
 * class as a Reserved entry. It is only logged as not listed. But once any entry
 * is left out, ArchFirmwareFindMemoryEntry answers OS_EINCOMPLETE. If an entry that
 * is not Reserved is left out, one ERROR is logged and the classifier answers
 * every range the kept entries do not cover as kernel RAM.
 *
 * @param boot The boot information from the loader. Memory.Entries must still
 *             be readable. Memory.EntrySize must be 0 (the BIOS loader leaves
 *             it 0) or sizeof(struct VBootMemoryEntry).
 * @return OS_EOK, also when entries were left out. OS_EINVALPARAMS if boot is
 *         NULL, or the map has no entries or another entry size. Nothing is
 *         changed then.
 */
KERNELAPI oserr_t KERNELABI
X86MemoryMapSave(
    _In_ const struct VBoot* boot);

#endif //!__X86_MEMORY_MAP_H__
