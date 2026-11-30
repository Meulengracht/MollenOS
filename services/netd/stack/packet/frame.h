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
 * A frame that is written straight into the transmit buffer of an adapter.
 *
 * The buffer is a slot of an adapter pool. It is not cleared between uses, so
 * it still holds the bytes of an earlier frame. Three rules keep those bytes
 * from being sent:
 *   - Bytes only enter the frame through the functions below. None of them
 *     hands out a pointer into the buffer.
 *   - Length only grows by bytes that were appended. The bridge sends Length
 *     bytes and nothing else.
 *   - A refused call leaves Length and the checksum request unchanged.
 *
 * A frame is written front to back: the link header, the network header, the
 * transport header and then the payload. A header is prepared in a small local
 * buffer and appended. A field that is only known later, such as a checksum,
 * is replaced with NetFrameWrite.
 *
 * A frame is a temporary object of the stack worker. See
 * docs/tx-direct-build-design.md for how the bridge and the output engine use
 * it.
 */

#ifndef __NETD_PACKET_FRAME_H__
#define __NETD_PACKET_FRAME_H__

#include "packet.h"

/**
 * @brief A checksum that the adapter fills in when the frame is sent. It has
 * the fields of NetAdapterTxChecksum_t (adapters/session/session.h), which the
 * packet layer cannot include.
 *
 * Start is the frame offset of the first summed byte, normally the start of
 * the TCP or UDP header. Zero means that nothing is requested. Offset is the
 * offset of the 16-bit checksum field from Start. The transport writes the
 * folded sum of the pseudo-header into that field, not inverted, in network
 * byte order. Every byte from Start to the end of the frame is then summed,
 * and the inverted result is stored in the field. With Udp set, a result of
 * zero is stored as 0xFFFF.
 */
typedef struct NetFrameChecksum {
    uint16_t Start;
    uint16_t Offset;
    bool     Udp;
} NetFrameChecksum_t;

/**
 * @brief One frame under construction. Treat all fields as private and use
 * the functions below. A frame whose Data is NULL is closed, and every
 * function refuses it.
 */
typedef struct NetFrame {
    // First byte of the link header in the adapter buffer.
    uint8_t*           Data;
    // The most bytes the frame may hold. Length never passes it.
    uint32_t           Limit;
    // Bytes written so far. This is the length that is sent.
    uint32_t           Length;
    // The checksum request, all zero while there is none.
    NetFrameChecksum_t Checksum;
    // Names the transmit record of the frame. Only the bridge reads it.
    uint64_t           Record;
} NetFrame_t;

/**
 * @brief Starts an empty frame in a buffer.
 *
 * @param data   First byte of the buffer. The buffer must stay valid and must
 *               not be read or written by anyone else until the frame is done.
 * @param limit  The most bytes the frame may hold. Must be nonzero and at
 *               most the size of the buffer.
 * @param record Value for the Record field.
 * @return OS_EOK, or OS_EINVALPARAMS for a missing frame or buffer or a limit
 *         of zero.
 */
__EXTERN oserr_t
NetFrameInit(
    _Out_ NetFrame_t* frame,
    _In_  uint8_t*    data,
    _In_  uint32_t    limit,
    _In_  uint64_t    record);

/**
 * @return True if the frame was started with NetFrameInit and not closed.
 */
static inline bool
NetFrameIsOpen(
    _In_ const NetFrame_t* frame)
{
    return frame != NULL && frame->Data != NULL;
}

/**
 * @return The number of bytes written so far. A transport reads it before it
 *         appends its header, to learn the offset of that header in the frame.
 */
static inline uint32_t
NetFrameGetLength(
    _In_ const NetFrame_t* frame)
{
    return frame->Length;
}

/**
 * @return The number of bytes that can still be appended.
 */
static inline uint32_t
NetFrameGetRemaining(
    _In_ const NetFrame_t* frame)
{
    return frame->Limit - frame->Length;
}

/**
 * @return The checksum request of the frame. Start is zero if there is none.
 */
static inline const NetFrameChecksum_t*
NetFrameGetChecksum(
    _In_ const NetFrame_t* frame)
{
    return &frame->Checksum;
}

/**
 * @brief Copies bytes to the end of the frame. The whole length is checked
 * before the first byte is copied.
 *
 * @param bytes  The bytes to copy. They must not lie inside the buffer of the
 *               frame. May be NULL when length is zero.
 * @param length Number of bytes. Zero is allowed and changes nothing.
 * @return OS_EOK, OS_EBUFFER if the bytes do not fit the limit, or
 *         OS_EINVALPARAMS for a closed frame, missing bytes or bytes inside
 *         the buffer of the frame.
 */
__EXTERN oserr_t
NetFrameAppend(
    _InOut_ NetFrame_t*    frame,
    _In_    const uint8_t* bytes,
    _In_    uint32_t       length);

/**
 * @brief Copies a range of a sealed packet to the end of the frame. The
 * packet is only read and stays with the caller.
 *
 * @param offset Start of the range, from the first byte of the packet.
 * @param length Length of the range. Zero is allowed and changes nothing.
 * @return OS_EOK, OS_EBUFFER if the range does not fit the limit or the
 *         packet, OS_EINVALPARAMS for a closed frame or a packet that is not
 *         sealed, or OS_ENOENT if the packet reference is stale.
 */
__EXTERN oserr_t
NetFrameAppendPacket(
    _In_    NetPacketContext_t*   context,
    _InOut_ NetFrame_t*           frame,
    _In_    const NetPacketRef_t* packetRef,
    _In_    uint32_t              offset,
    _In_    uint32_t              length);

/**
 * @brief Replaces bytes that were already written. This is for a field that
 * is known late, such as a length or a checksum. It never makes the frame
 * longer.
 *
 * @param offset Frame offset of the first byte to replace.
 * @param bytes  The new bytes. They must not lie inside the buffer of the
 *               frame.
 * @param length Number of bytes. The range must end at or before the length
 *               of the frame.
 * @return OS_EOK, OS_EBUFFER if the range passes the written bytes, or
 *         OS_EINVALPARAMS for a closed frame, missing bytes or bytes inside
 *         the buffer of the frame.
 */
__EXTERN oserr_t
NetFrameWrite(
    _InOut_ NetFrame_t*    frame,
    _In_    uint32_t       offset,
    _In_    const uint8_t* bytes,
    _In_    uint32_t       length);

/**
 * @brief Asks the adapter to fill in one checksum, see NetFrameChecksum_t. A
 * frame takes one request. The transport appends its header first, with the
 * pseudo-header sum in the checksum field, so the field must already be
 * written when this is called. The payload may follow later.
 *
 * @param start  Frame offset of the first summed byte. Must be nonzero.
 * @param offset Offset of the 16-bit checksum field from start.
 * @param udp    Store a computed zero as 0xFFFF.
 * @return OS_EOK, OS_EBUFFER if the checksum field is not within the written
 *         bytes, OS_EEXISTS if the frame already has a request, or
 *         OS_EINVALPARAMS for a closed frame or a start of zero.
 */
__EXTERN oserr_t
NetFrameSetChecksum(
    _InOut_ NetFrame_t* frame,
    _In_    uint32_t    start,
    _In_    uint32_t    offset,
    _In_    bool        udp);

#endif //!__NETD_PACKET_FRAME_H__
