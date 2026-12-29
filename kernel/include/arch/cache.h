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
 * Data Cache Maintenance Interface
 * - Cache line size and DMA cache operations for non-coherent devices.
 */

#ifndef __VALI_ARCH_CACHE_H__
#define __VALI_ARCH_CACHE_H__

#include <os/osdefs.h>

/**
 * @brief Returns the smallest data cache line size in bytes.
 *
 * Cache maintenance operates on whole lines. Callers use this value to check
 * whether a memory block shares a cache line with unrelated data.
 *
 * @return Data cache line size in bytes.
 */
KERNELAPI size_t KERNELABI
ArchDataCacheLineSize(void);

/**
 * @brief Writes cached CPU data for a block of physical RAM back to memory.
 *
 * A device that cannot see the CPU cache reads memory directly, so data the
 * CPU wrote must reach memory before such a device reads it. The cached copy
 * stays valid. Whole cache lines touching the block are affected. Does nothing
 * when devices see the CPU cache.
 *
 * @param physical Physical start address of the block.
 * @param length   Number of bytes in the block.
 */
KERNELAPI void KERNELABI
ArchDataCacheClean(
    _In_ uintptr_t physical,
    _In_ size_t    length);

/**
 * @brief Discards cached copies of a block of physical RAM.
 *
 * After a device writes memory directly, older cached copies hide the new data
 * from the CPU. Any unwritten CPU changes in affected lines are lost, so the
 * caller must be the sole user of every byte in every touched line. Does
 * nothing when devices see the CPU cache.
 *
 * @param physical Physical start address of the block.
 * @param length   Number of bytes in the block.
 */
KERNELAPI void KERNELABI
ArchDataCacheInvalidate(
    _In_ uintptr_t physical,
    _In_ size_t    length);

/**
 * @brief Writes back and then discards cached copies of a block of physical RAM.
 *
 * Used before a device writes memory: writing back first prevents losing CPU
 * data, and discarding prevents an old cached line from overwriting the device's
 * data later. Does nothing when devices see the CPU cache.
 *
 * @param physical Physical start address of the block.
 * @param length   Number of bytes in the block.
 */
KERNELAPI void KERNELABI
ArchDataCacheCleanInvalidate(
    _In_ uintptr_t physical,
    _In_ size_t    length);

#endif //!__VALI_ARCH_CACHE_H__
