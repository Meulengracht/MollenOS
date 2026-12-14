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
 * x86 IOMMU Register Access (MMIO)
 * Helpers that read and write the registers of an x86 IOMMU unit through the
 * kernel virtual address that X86MapDevice returned. That mapping is
 * uncached, so every access goes straight to the unit.
 *
 * Callers must pass an offset inside that mapped window, aligned to 4 bytes
 * for 32-bit accesses or 8 bytes for 64-bit accesses. Host unit tests replace
 * these helpers per backend to send reads and writes to a register model.
 *
 * Built for AMD64 only (docs/iommu-patch-5a.md, C6). The 64-bit accesses are
 * single instructions there.
 */

#ifndef __X86_IOMMU_MMIO_H__
#define __X86_IOMMU_MMIO_H__

#include <os/osdefs.h>
#include <stdatomic.h>

/**
 * @brief Reads a 32-bit IOMMU register without compiler caching.
 *
 * @param base   Kernel virtual base address of the unit's register window.
 * @param offset 4-byte-aligned byte offset from base.
 * @return The current 32-bit register value.
 */
static inline uint32_t
__X86IOMMURead32(
    _In_ uintptr_t    base,
    _In_ unsigned int offset)
{
    return *(volatile uint32_t*)(base + offset);
}

/**
 * @brief Reads a 64-bit IOMMU register without compiler caching.
 *
 * @param base   Kernel virtual base address of the unit's register window.
 * @param offset 8-byte-aligned byte offset from base.
 * @return The current 64-bit register value.
 */
static inline uint64_t
__X86IOMMURead64(
    _In_ uintptr_t    base,
    _In_ unsigned int offset)
{
    return *(volatile uint64_t*)(base + offset);
}

/**
 * @brief Writes a 32-bit IOMMU register immediately.
 *
 * @param base   Kernel virtual base address of the unit's register window.
 * @param offset 4-byte-aligned byte offset from base.
 * @param value  32-bit value to write.
 */
static inline void
__X86IOMMUWrite32(
    _In_ uintptr_t    base,
    _In_ unsigned int offset,
    _In_ uint32_t     value)
{
    *(volatile uint32_t*)(base + offset) = value;
}

/**
 * @brief Writes a 64-bit IOMMU register immediately.
 *
 * @param base   Kernel virtual base address of the unit's register window.
 * @param offset 8-byte-aligned byte offset from base.
 * @param value  64-bit value to write.
 */
static inline void
__X86IOMMUWrite64(
    _In_ uintptr_t    base,
    _In_ unsigned int offset,
    _In_ uint64_t     value)
{
    *(volatile uint64_t*)(base + offset) = value;
}

/**
 * @brief Keeps memory accesses on both sides of this call in program order.
 *
 * x86 does not reorder one store with another, also not a store to normal
 * memory with a later store to an uncached register. The compiler may still
 * move a plain store past a volatile register access. This call stops the
 * compiler from doing that, and the CPU too: with the kernel's -mno-sse
 * flags, clang emits a locked instruction (lock or) as a full fence. It is
 * needed in two places:
 * - Before a register write that tells the unit to read memory, such as the
 *   tail of the invalidation queue, so the entries the CPU wrote are in memory
 *   first.
 * - After reading a status word that the unit wrote, so later reads do not
 *   see data from before that write.
 * The kernel has no inline assembly on x86, so this uses the C11 fence.
 */
static inline void
__X86IOMMUBarrier(void)
{
    atomic_thread_fence(memory_order_seq_cst);
}

#endif //!__X86_IOMMU_MMIO_H__
