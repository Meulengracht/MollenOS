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
 * Memory-Mapped I/O Register Access
 * Helpers for reading and writing device registers through a kernel virtual
 * address returned by Arm64MapDevice.
 *
 * Callers must pass an offset inside the mapped window, aligned to 4 bytes
 * for 32-bit accesses or 8 bytes for 64-bit accesses. Host tests may swap
 * these out per backend to route reads and writes into fake register models.
 */

#ifndef __VALI_ARM64_MMIO_H__
#define __VALI_ARM64_MMIO_H__

#include <os/osdefs.h>

// Byte stride of 32-bit MMIO registers used by UART and SPCR checks.
#define ARM64_MMIO_REGISTER_SIZE 4U

/**
 * @brief Reads a 32-bit MMIO register without compiler caching.
 *
 * @param base   Kernel virtual base address of the mapped register window.
 * @param offset 4-byte-aligned byte offset from base.
 * @return The current 32-bit register value.
 */
static inline uint32_t
Arm64MmioRead32(
    _In_ uintptr_t    base,
    _In_ unsigned int offset)
{
    return *(volatile uint32_t*)(base + offset);
}

/**
 * @brief Reads a 64-bit MMIO register without compiler caching.
 *
 * @param base   Kernel virtual base address of the mapped register window.
 * @param offset 8-byte-aligned byte offset from base.
 * @return The current 64-bit register value.
 */
static inline uint64_t
Arm64MmioRead64(
    _In_ uintptr_t    base,
    _In_ unsigned int offset)
{
    return *(volatile uint64_t*)(base + offset);
}

/**
 * @brief Writes a 32-bit MMIO register immediately.
 *
 * @param base   Kernel virtual base address of the mapped register window.
 * @param offset 4-byte-aligned byte offset from base.
 * @param value  32-bit value to write.
 */
static inline void
Arm64MmioWrite32(
    _In_ uintptr_t    base,
    _In_ unsigned int offset,
    _In_ uint32_t     value)
{
    *(volatile uint32_t*)(base + offset) = value;
}

/**
 * @brief Writes a 64-bit MMIO register immediately.
 *
 * @param base   Kernel virtual base address of the mapped register window.
 * @param offset 8-byte-aligned byte offset from base.
 * @param value  64-bit value to write.
 */
static inline void
Arm64MmioWrite64(
    _In_ uintptr_t    base,
    _In_ unsigned int offset,
    _In_ uint64_t     value)
{
    *(volatile uint64_t*)(base + offset) = value;
}

/**
 * @brief Ensures earlier memory and register operations finish before later ones.
 *
 * Issues a full-system Data Synchronization Barrier (dsb sy) so descriptors in
 * RAM reach devices before doorbell or producer writes, register writes finish
 * before status reads, and device updates are visible before CPU reads.
 * Full-system scope covers non-cacheable Normal memory pools as well as
 * coherent device memory.
 */
static inline void
Arm64MmioBarrier(void)
{
    __asm__ volatile("dsb sy" ::: "memory");
}

#endif //!__VALI_ARM64_MMIO_H__
