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
 * Power-of-two and alignment predicates shared across kernel memory, DMA,
 * and shared-memory subsystems.
 */

#ifndef __UTILS_ALIGN_H__
#define __UTILS_ALIGN_H__

#include <os/osdefs.h>

/**
 * @brief Reports whether value is a nonzero power of two.
 *
 * @param value Unsigned 64-bit value to test.
 * @return True if value has exactly one bit set.
 */
static inline bool
IsPowerOfTwo64(
    _In_ uint64_t value)
{
    return value != 0 && (value & (value - 1)) == 0;
}

/**
 * @brief Reports whether value is zero or a power of two.
 *
 * @param value Unsigned 64-bit value to test.
 * @return True if value is zero or has exactly one bit set.
 */
static inline bool
IsZeroOrPowerOfTwo64(
    _In_ uint64_t value)
{
    return (value & (value - 1)) == 0;
}

/**
 * @brief Reports whether value is aligned to alignment.
 *
 * Callers must ensure alignment is a nonzero power of two.
 *
 * @param value     Address or length to test.
 * @param alignment Nonzero power-of-two boundary.
 * @return True if value is a multiple of alignment.
 */
static inline bool
IsAligned64(
    _In_ uint64_t value,
    _In_ uint64_t alignment)
{
    return (value & (alignment - 1)) == 0;
}

#endif //!__UTILS_ALIGN_H__
