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
 * x86 helpers for kernel code that drives a device itself:
 * - X86MapDevice maps device registers, and only where the memory map
 *   (ArchFirmwareClassifyMemory) lists no RAM.
 * - X86CacheFlushRange writes CPU cache lines back to memory with clflush.
 * The instructions themselves are in _irq.s (__mfence, __clflush), so host
 * tests can link this file against recorders in their place.
 */

#define __MODULE "X86DEV"

#include <arch/cache.h>
#include <arch/firmware.h>
#include <arch/mmu.h>
#include <x86/device.h>
#include <x86/memory.h>
#include <debug.h>
#include <memoryspace.h>

// The end of the physical addresses a page table entry can hold. i386 uses
// 32-bit entries without PAE, so physical addresses end at 4 GiB. AMD64
// entries hold address bits 51:12, and the bits above them are flag bits.
// A CPU may support fewer address bits (CPUID leaf 0x80000008). That limit
// is not checked here, as the kernel does not read that leaf.
#if defined(__i386__)
#define __PHYSICAL_ADDRESS_END 0x100000000ULL
#else
#define __PHYSICAL_ADDRESS_END 0x10000000000000ULL
#endif

// Wait until every earlier load and store is done (_irq.s).
extern void __mfence(void);
// Write the cache line that holds the address back to memory and drop it
// from every cache (_irq.s).
extern void __clflush(const void* address);

/**
 * @brief Gives a readable name for a class of ArchFirmwareClassifyMemory.
 *
 * @param memoryClass The class.
 * @return A constant string for the log.
 */
static const char*
__ClassName(
    _In_ enum FirmwareMemoryClass memoryClass)
{
    switch (memoryClass) {
        case FirmwareMemoryClassDevice:      return "device registers";
        case FirmwareMemoryClassFirmwareRam: return "firmware RAM";
        case FirmwareMemoryClassKernelRam:   return "kernel RAM";
    }
    return "unknown";
}

/**
 * @brief Logs why X86MapDevice refused a range that is not device registers.
 *
 * When a memory map entry decided the answer, its address, type (enum
 * VBootMemoryType) and attribute bits (VBOOT_MEMORY_*) are printed too.
 *
 * @param physical       First byte the caller asked for.
 * @param length         Length the caller asked for.
 * @param classification The answer of ArchFirmwareClassifyMemory.
 */
static void
__LogRefusedMemory(
    _In_ uint64_t                                   physical,
    _In_ uint64_t                                   length,
    _In_ const FirmwareMemoryClassification_t* classification)
{
    if (classification->Listing == FirmwareMemoryVisibilityMemoryMap) {
        ERROR("X86MapDevice: refused 0x%llx (0x%llx bytes), the range is %s, "
              "memory map entry at 0x%llx type %u attributes 0x%llx",
              (unsigned long long)physical, (unsigned long long)length,
              __ClassName(classification->Class),
              (unsigned long long)classification->EntryAddress, classification->EntryType,
              (unsigned long long)classification->EntryAttributes);
        return;
    }
    ERROR("X86MapDevice: refused 0x%llx (0x%llx bytes), the range is %s, not in the memory map",
          (unsigned long long)physical, (unsigned long long)length,
          __ClassName(classification->Class));
}

uintptr_t
X86MapDevice(
    _In_ uint64_t physical,
    _In_ uint64_t length)
{
    FirmwareMemoryClassification_t classification = { 0 };
    uint64_t                            offset = physical & (PAGE_SIZE - 1);
    uint64_t                            base = physical - offset;
    uint64_t                            mappedLength;
    vaddr_t                             virtual;
    oserr_t                             status;

    // Check the range before it is rounded out to whole pages. It must hold
    // at least one byte, and its last byte must be below
    // __PHYSICAL_ADDRESS_END. That also rules out a range that wraps past the
    // end of the 64-bit address space.
    if (length == 0 || physical >= __PHYSICAL_ADDRESS_END ||
        length > __PHYSICAL_ADDRESS_END - physical) {
        ERROR("X86MapDevice: invalid range 0x%llx (0x%llx bytes), it must hold at least one byte "
              "and end at or below 0x%llx",
              (unsigned long long)physical, (unsigned long long)length,
              (unsigned long long)__PHYSICAL_ADDRESS_END);
        return 0;
    }

    // __PHYSICAL_ADDRESS_END is page aligned, so rounding the end of the range
    // up to a page can't pass it, and the sum can't overflow. The length in
    // whole pages must still fit a size_t for the calls below. On i386 a range
    // of all 4 GiB does not.
    mappedLength = (offset + length + PAGE_SIZE - 1) & ~((uint64_t)PAGE_SIZE - 1);
    if ((size_t)mappedLength != mappedLength) {
        ERROR("X86MapDevice: range 0x%llx (0x%llx bytes) is too long to map",
              (unsigned long long)physical, (unsigned long long)length);
        return 0;
    }

    // Firmware tables can be wrong, so we can't be sure the address really
    // holds device registers. If it is RAM, the caller would write into memory
    // the kernel uses, through a second mapping with other cache settings. So
    // the whole pages are checked against the memory map first, and only
    // device registers are mapped.
    status = ArchFirmwareClassifyMemory(base, (size_t)mappedLength, &classification);
    if (status != OS_EOK) {
        ERROR("X86MapDevice: checking 0x%llx (0x%llx bytes) failed: %u",
              (unsigned long long)base, (unsigned long long)mappedLength, status);
        return 0;
    }
    if (classification.Class != FirmwareMemoryClassDevice) {
        __LogRefusedMemory(physical, length, &classification);
        return 0;
    }

    // MAPPING_PHYSICAL_CONTIGUOUS maps the pages from PhysicalStart on, so a
    // window of several pages needs no list of pages.
    // MAPPING_PERSISTENT keeps the pages away from the page allocator, as
    // they are registers and not RAM. MAPPING_DEVICE has no page table bit on
    // x86. It only says what the mapping holds. The mapping is for the kernel
    // only and does not ask for execute rights, so there is no
    // MAPPING_USERSPACE and no MAPPING_EXECUTABLE.
    status = MemorySpaceMap(
        GetDomainMemorySpace(),
        &(struct MemorySpaceMapOptions) {
            .PhysicalStart = (paddr_t)base,
            .Length = (size_t)mappedLength,
            .Flags = MAPPING_COMMIT | MAPPING_NOCACHE | MAPPING_DEVICE | MAPPING_PERSISTENT,
            .PlacementFlags = MAPPING_PHYSICAL_CONTIGUOUS | MAPPING_VIRTUAL_GLOBAL
        },
        &virtual
    );
    if (status != OS_EOK) {
        ERROR("X86MapDevice: mapping 0x%llx (0x%llx bytes) failed: %u",
              (unsigned long long)base, (unsigned long long)mappedLength, status);
        return 0;
    }

    return (uintptr_t)virtual + (uintptr_t)offset;
}

void
X86CacheFlushRange(
    _In_ const void* address,
    _In_ size_t      length)
{
    uintptr_t start = (uintptr_t)address;
    size_t    lineSize = ArchDataCacheLineSize();
    uintptr_t lastByte;
    uintptr_t firstLine;
    uintptr_t lastLine;
    uintptr_t line;

    if (length == 0) {
        return;
    }

    // cpu.c reads the line size from CPUID leaf 1. With a size of zero there
    // are no lines to step through. A range that wraps past the end of the
    // address space is not kernel memory.
    if (lineSize == 0 || length - 1 > UINTPTR_MAX - start) {
        ERROR("X86CacheFlushRange: can't flush 0x%llx (0x%llx bytes) with cache lines of %llu bytes",
              (unsigned long long)start, (unsigned long long)length, (unsigned long long)lineSize);
        return;
    }

    // Flush from the line that holds the first byte to the line that holds
    // the last byte, so a first and a last line that the range only partly
    // covers are flushed too. The line size is not assumed to be a power of
    // two. The loop stops at the last line instead of comparing with the end
    // of the range, so a range in the last line of the address space can't
    // make the address wrap.
    lastByte = start + (length - 1);
    firstLine = start - (start % lineSize);
    lastLine = lastByte - (lastByte % lineSize);

    // The first fence makes the earlier writes to the range reach the cache
    // before their lines are flushed. The second makes every flush finish
    // before the caller tells the device to read the memory.
    __mfence();
    for (line = firstLine; ; line += lineSize) {
        __clflush((const void*)line);
        if (line == lastLine) {
            break;
        }
    }
    __mfence();
}
