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
 * x86 helpers for kernel code that drives a device itself, such as an IOMMU
 * unit (components/device.c):
 * - X86MapDevice maps the registers of the device into the kernel.
 * - X86CacheFlushRange writes CPU cache lines back to memory, for a device
 *   that reads memory without looking in the CPU caches.
 */

#ifndef __X86_DEVICE_H__
#define __X86_DEVICE_H__

#include <os/osdefs.h>

/**
 * @brief Maps physical device registers so the kernel can access them.
 *
 * Memory initialization must have completed, and the memory map must have
 * been saved (X86MemoryMapSave). The mapping is never removed, so call this
 * once for each register window and keep the address.
 *
 * The call refuses:
 * - an empty range,
 * - a range that wraps past the end of the 64-bit address space,
 * - a range that reaches past the physical addresses a page table entry of
 *   this build can hold (4 GiB on i386, 4 PiB on AMD64),
 * - a range that ArchFirmwareClassifyMemory does not report as device
 *   registers. RAM must not get a second, uncached mapping. Firmware tables
 *   can be wrong, so this is checked for every range.
 * Each refusal and each failure logs one error.
 *
 * The mapping is uncached, persistent and in global kernel memory. User mode
 * can't access it, and it does not ask for execute rights. All pages that hold
 * the range are mapped, and the offset into the first page is kept in the
 * returned address. This is the contract of Arm64MapDevice on AArch64.
 *
 * @param physical The physical address of the first device byte to access.
 * @param length   The number of bytes in the device range to map.
 * @return The kernel virtual address of the first requested byte, or zero if
 *         the range can't be mapped.
 */
KERNELAPI uintptr_t KERNELABI
X86MapDevice(
    _In_ uint64_t physical,
    _In_ uint64_t length);

/**
 * @brief Writes the CPU cache lines of a range of kernel memory back to
 * memory, and drops them from the caches.
 *
 * A device that reads memory without looking in the CPU caches would read old
 * data for the lines the CPU has changed. After this call it reads what the
 * CPU wrote. The call runs `mfence`, one `clflush` for each cache line, and
 * `mfence` again. The fences make sure every earlier write is in the cache
 * before the flush, and every flush is done before the call returns. Every
 * line the range touches is flushed, also a first and a last line that the
 * range only partly covers. The line size is the one cpu.c reads from CPUID
 * leaf 1 (ArchDataCacheLineSize).
 *
 * The CPU must have `clflush` and `mfence`. Check
 * CpuHasFeatures(0, CPUID_FEAT_EDX_CLF | CPUID_FEAT_EDX_SSE2) == OS_EOK once
 * before relying on this call, on AMD64 too. A CPU without them stops with an
 * invalid opcode fault.
 *
 * @param address The first byte of the range. The range must be mapped.
 * @param length  The number of bytes in the range. Zero does nothing.
 */
KERNELAPI void KERNELABI
X86CacheFlushRange(
    _In_ const void* address,
    _In_ size_t      length);

#endif //!__X86_DEVICE_H__
