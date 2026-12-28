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
 * x86 Memory-Mapped I/O Register Access
 * Helpers for reading and writing device registers through an uncached kernel
 * virtual address returned by X86MapDevice.
 *
 * Callers must pass an offset inside the mapped window, aligned to 4 bytes
 * for 32-bit accesses or 8 bytes for 64-bit accesses. Host tests may replace
 * these helpers per backend to route reads and writes into a register model.
 */

#ifndef __VALI_X86_MMIO_H__
#define __VALI_X86_MMIO_H__

#include <os/osdefs.h>
#include <stdatomic.h>

/**
 * @brief Reads a 32-bit MMIO register without compiler caching.
 *
 * @param base   Kernel virtual base address of the register window.
 * @param offset 4-byte-aligned byte offset from base.
 * @return The current 32-bit register value.
 */
static inline uint32_t
X86MmioRead32(
    _In_ uintptr_t    base,
    _In_ unsigned int offset)
{
    return *(volatile uint32_t*)(base + offset);
}

/**
 * @brief Reads a 64-bit MMIO register without compiler caching.
 *
 * @param base   Kernel virtual base address of the register window.
 * @param offset 8-byte-aligned byte offset from base.
 * @return The current 64-bit register value.
 */
static inline uint64_t
X86MmioRead64(
    _In_ uintptr_t    base,
    _In_ unsigned int offset)
{
    return *(volatile uint64_t*)(base + offset);
}

/**
 * @brief Writes a 32-bit MMIO register immediately.
 *
 * @param base   Kernel virtual base address of the register window.
 * @param offset 4-byte-aligned byte offset from base.
 * @param value  32-bit value to write.
 */
static inline void
X86MmioWrite32(
    _In_ uintptr_t    base,
    _In_ unsigned int offset,
    _In_ uint32_t     value)
{
    *(volatile uint32_t*)(base + offset) = value;
}

/**
 * @brief Writes a 64-bit MMIO register immediately.
 *
 * @param base   Kernel virtual base address of the register window.
 * @param offset 8-byte-aligned byte offset from base.
 * @param value  64-bit value to write.
 */
static inline void
X86MmioWrite64(
    _In_ uintptr_t    base,
    _In_ unsigned int offset,
    _In_ uint64_t     value)
{
    *(volatile uint64_t*)(base + offset) = value;
}

/**
 * @brief Keeps memory accesses on both sides of this call in program order.
 *
 * x86 does not reorder one store with another, including a store to normal
 * memory before a store to an uncached register. The compiler may still move a
 * plain store past a volatile register access. This barrier stops both the
 * compiler and the CPU: with the kernel's -mgeneral-regs-only flags, clang
 * emits a locked instruction (lock or) as a full fence.
 *
 * Use before a register write that tells a device to read memory, such as the
 * tail of a command queue, and after reading a status word that the device
 * wrote. The kernel avoids inline assembly on x86, so this uses a C11 fence.
 */
static inline void
X86MmioBarrier(void)
{
    atomic_thread_fence(memory_order_seq_cst);
}

#endif //!__VALI_X86_MMIO_H__
