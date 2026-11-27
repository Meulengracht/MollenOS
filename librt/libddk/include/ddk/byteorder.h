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
 *
 * Numbers stored with the high byte first (big-endian).
 *
 * Network protocol headers and the cells of a device tree property store a
 * number with its most significant byte first. These helpers read and write
 * such a number one byte at a time. The result is the same on every processor,
 * and the bytes need no alignment.
 *
 * The caller makes sure that the bytes are there: two for a 16-bit number and
 * four for a 32-bit number.
 *
 * This header includes only os/osdefs.h, so the host tests can use it as it
 * is. The boot loaders and the kernel cannot include DDK headers and use
 * FdtReadBe32 from fdt/reader.h for device tree cells.
 */

#ifndef __DDK_BYTEORDER_H__
#define __DDK_BYTEORDER_H__

#include <os/osdefs.h>
#include <stdint.h>

/**
 * @brief Reads a 16-bit number that is stored with its high byte first.
 *
 * @param bytes Two readable bytes.
 */
static inline uint16_t
DDKReadBe16(
    _In_ const uint8_t* bytes)
{
    return (uint16_t)(((uint16_t)bytes[0] << 8) | bytes[1]);
}

/**
 * @brief Reads a 32-bit number that is stored with its high byte first.
 *
 * @param bytes Four readable bytes.
 */
static inline uint32_t
DDKReadBe32(
    _In_ const uint8_t* bytes)
{
    return ((uint32_t)bytes[0] << 24) | ((uint32_t)bytes[1] << 16) |
           ((uint32_t)bytes[2] << 8)  | bytes[3];
}

/**
 * @brief Stores a 16-bit number with its high byte first.
 *
 * @param bytes Two writable bytes.
 */
static inline void
DDKWriteBe16(
    _Out_ uint8_t* bytes,
    _In_  uint16_t value)
{
    bytes[0] = (uint8_t)(value >> 8);
    bytes[1] = (uint8_t)(value & 0xFF);
}

/**
 * @brief Stores a 32-bit number with its high byte first.
 *
 * @param bytes Four writable bytes.
 */
static inline void
DDKWriteBe32(
    _Out_ uint8_t* bytes,
    _In_  uint32_t value)
{
    bytes[0] = (uint8_t)(value >> 24);
    bytes[1] = (uint8_t)((value >> 16) & 0xFF);
    bytes[2] = (uint8_t)((value >> 8) & 0xFF);
    bytes[3] = (uint8_t)(value & 0xFF);
}

#endif //!__DDK_BYTEORDER_H__
