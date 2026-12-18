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
 *
 * Checked reads over a sealed packet.
 *
 * A cursor walks through a part of a packet whose layout is not fixed, such
 * as a list of options, and checks every read against the end of its range. A
 * header with a fixed layout is copied out once with NetPacketCopyTo instead,
 * and its fields are read at named offsets with the DDK byte-order helpers
 * (see link/ethernet.c and ipv4/ipv4.c). Neither way casts packet memory to a
 * structure, since a header can be split over two slices and is rarely
 * aligned.
 *
 * A cursor is a temporary object. It does not add a storage reference, so it
 * must not be used after its packet is released.
 */

#ifndef __NETD_PACKET_CURSOR_H__
#define __NETD_PACKET_CURSOR_H__

#include "packet.h"

/**
 * @brief A read position inside a range of a sealed packet. Treat all fields
 * as private and use the functions below.
 */
typedef struct NetCursor {
    NetPacketContext_t* Context;
    NetPacketRef_t      Packet;
    // Limit and Position are byte offsets from the first visible byte of the
    // packet. Position starts at the start of the range and never passes
    // Limit.
    uint32_t            Limit;
    uint32_t            Position;
    // Where the last read ended, so the next read does not search from the
    // first slice.
    uint32_t            SliceIndex;
    uint32_t            SliceStart;
} NetCursor_t;

/**
 * @brief Starts a cursor over a range of a sealed packet. The range is checked
 * against the packet length by subtraction, so it cannot overflow.
 *
 * @param offset Start of the range, from the first byte of the packet.
 * @param length Length of the range. The cursor never reads past it, which
 *        lets a parser exclude link padding after the IP datagram.
 * @return OS_EOK, OS_EBUFFER if the range is outside the packet,
 *         OS_EINVALPARAMS if the packet is not sealed, or OS_ENOENT if the
 *         reference is stale.
 */
__EXTERN oserr_t
NetCursorInit(
    _In_  NetPacketContext_t*   context,
    _In_  const NetPacketRef_t* packetRef,
    _In_  uint32_t              offset,
    _In_  uint32_t              length,
    _Out_ NetCursor_t*          cursorOut);

/**
 * @return The position of the cursor, counted from the first byte of the packet.
 */
static inline uint32_t
NetCursorGetPosition(
    _In_ const NetCursor_t* cursor)
{
    return cursor->Position;
}

/**
 * @return The number of bytes left before the limit.
 */
static inline uint32_t
NetCursorGetRemaining(
    _In_ const NetCursor_t* cursor)
{
    return cursor->Limit - cursor->Position;
}

/**
 * @brief Moves the cursor forward. Like all cursor operations, a failure
 * leaves the cursor unchanged.
 *
 * @return OS_EOK or OS_EBUFFER if fewer than length bytes remain.
 */
__EXTERN oserr_t
NetCursorSkip(
    _InOut_ NetCursor_t* cursor,
    _In_    uint32_t     length);

/**
 * @brief Lowers the limit so that only length more bytes can be read. This
 * is used to restrict a transport parser to the IP payload length.
 *
 * @return OS_EOK or OS_EBUFFER if more than the remaining bytes were requested.
 */
__EXTERN oserr_t
NetCursorLimit(
    _InOut_ NetCursor_t* cursor,
    _In_    uint32_t     length);

/**
 * @brief Copies length bytes to destination and moves past them. The whole
 * read is checked before the first byte is copied, even if it crosses slices.
 * A failed read leaves the position and the output unchanged. The exception
 * is a packet that turns out to be inconsistent, which faults the context.
 *
 * @return OS_EOK, OS_EBUFFER if fewer than length bytes remain, or OS_ENOENT
 *         if the packet is gone.
 */
__EXTERN oserr_t
NetCursorRead(
    _InOut_ NetCursor_t* cursor,
    _Out_   void*        destination,
    _In_    uint32_t     length);

/**
 * @brief Reads one byte, or a big-endian 16 or 32-bit value and returns it in
 * host order. Same failure rules as NetCursorRead.
 */
__EXTERN oserr_t
NetCursorReadU8(
    _InOut_ NetCursor_t* cursor,
    _Out_   uint8_t*     valueOut);

__EXTERN oserr_t
NetCursorReadBe16(
    _InOut_ NetCursor_t* cursor,
    _Out_   uint16_t*    valueOut);

__EXTERN oserr_t
NetCursorReadBe32(
    _InOut_ NetCursor_t* cursor,
    _Out_   uint32_t*    valueOut);

/**
 * @brief Exposes the next contiguous read-only bytes, up to the limit. It does
 * not move the cursor and does not promise the rest of the packet is
 * contiguous. Call NetCursorSkip with the returned length to continue. The
 * pointer is only valid while the packet stays alive and is not handed to
 * another handler. Use it at once, for checksums and bulk copies, and discard it
 * before waiting or releasing the packet.
 *
 * @param dataOut Receives the bytes, or NULL if nothing remains.
 * @param lengthOut Receives the number of bytes, zero if nothing remains.
 * @return OS_EOK, also when nothing remains, or OS_ENOENT if the packet is gone.
 */
__EXTERN oserr_t
NetCursorGetSpan(
    _InOut_ NetCursor_t*    cursor,
    _Out_   const uint8_t** dataOut,
    _Out_   uint32_t*       lengthOut);

#endif //!__NETD_PACKET_CURSOR_H__
