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
 * A frame that is written straight into its buffer. The buffer is a transmit
 * slot of an adapter pool (see NetBridgeTxBegin), or a block of the packet
 * layer for a frame that has to wait (see NetFrameOpenPacket). The code that
 * writes the frame is the same for both.
 *
 * The buffer is not cleared between uses, so it still holds the bytes of an
 * earlier frame. Three rules keep those bytes from being sent:
 *   - Bytes only enter the frame through the functions below. None of them
 *     hands out a pointer into the buffer.
 *   - Length only grows by bytes that were appended. The bridge sends Length
 *     bytes and nothing else, and a sealed packet holds only those bytes.
 *   - A refused call leaves Length and the checksum request unchanged.
 *
 * A frame is written front to back: the link header, the network header, the
 * transport header and then the payload. A header is prepared in a small local
 * buffer and appended. Bytes that were appended are never changed, so every
 * field of a header must be known before the header is appended.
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
 * @brief The protocol that a data frame is sent for. The bridge counts the
 * data frames of each sender and keeps one place per interface free for every
 * sender that has no frame there (see NetBridgeTxBegin). DHCP messages are
 * datagrams, so they count as UDP.
 */
enum NetFrameSender {
    // No sender. Only control frames may leave it out, such as those of ARP.
    NET_FRAME_SENDER_NONE = 0,
    NET_FRAME_SENDER_ICMP,
    NET_FRAME_SENDER_UDP,
    NET_FRAME_SENDER_TCP,
    // One more than the last sender, for an array indexed by sender.
    NET_FRAME_SENDER_END
};

// The number of senders that data frames are counted for.
#define NET_FRAME_SENDER_COUNT (NET_FRAME_SENDER_END - 1)

/**
 * @brief One frame under construction. Treat all fields as private and use
 * the functions below. A frame whose Data is NULL is closed, and every
 * function refuses it.
 */
typedef struct NetFrame {
    // First byte of the link header in the buffer.
    uint8_t*           Data;
    // The most bytes the frame may hold. Length never passes it.
    uint32_t           Limit;
    // Bytes written so far. This is the length that is sent.
    uint32_t           Length;
    // The checksum request, all zero while there is none.
    NetFrameChecksum_t Checksum;
    // Names the current use of the buffer. For an adapter slot it is the
    // cookie of the transmit record, which only the bridge reads. For a packet
    // block it is the generation of the block, see NetFrameSealPacket.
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

/**
 * @brief Starts an empty frame in a new packet that holds one storage block.
 * The caller writes the frame with the functions above and then seals it with
 * NetFrameSealPacket. To give the frame up it releases the packet instead
 * (NetPacketRelease), and must not use the frame object after that.
 *
 * The block comes from the pool with the smallest blocks that hold limit
 * bytes. Pools with larger blocks are not tried when that pool is empty, so
 * small frames cannot use up the blocks that large frames need. The packet is
 * a data packet. Until it is sealed it is empty, and the packet functions
 * neither change nor read its bytes.
 *
 * @param limit     The most bytes the frame may hold. Must be nonzero.
 * @param frameOut  Receives the empty frame. It is closed on failure.
 * @param packetOut Receives the reference of the packet. Must be invalid on
 *                  entry and is left invalid on failure.
 * @return OS_EOK, OS_EINVALPARAMS, OS_EBUFFER if limit is above the packet
 *         limit or no block is that large, OS_EBUSY if no block of the pool or
 *         no packet descriptor is free, or OS_EUNKNOWN if the context is
 *         faulted. Nothing is held on failure.
 */
__EXTERN oserr_t
NetFrameOpenPacket(
    _In_  NetPacketContext_t* context,
    _In_  uint32_t            limit,
    _Out_ NetFrame_t*         frameOut,
    _Out_ NetPacketRef_t*     packetOut);

/**
 * @brief Ends a frame from NetFrameOpenPacket and seals its packet. The packet
 * then holds exactly the bytes that were written. The frame object is closed.
 *
 * @param frame       The frame to end. It must have at least one byte.
 * @param packetRef   The packet that was opened together with the frame.
 * @param checksumOut Receives the checksum request of the frame, which the
 *                    packet does not keep. Start is zero if there is none.
 * @return OS_EOK, OS_EINVALPARAMS for a closed or empty frame, a frame that
 *         does not belong to the packet or a packet without an open frame,
 *         OS_ENOENT for a stale packet reference, or OS_EUNKNOWN if the packet
 *         is inconsistent (the context is faulted). The frame and the packet
 *         are unchanged after every other failure. The caller still releases
 *         the packet after any of them.
 */
__EXTERN oserr_t
NetFrameSealPacket(
    _In_    NetPacketContext_t*   context,
    _InOut_ NetFrame_t*           frame,
    _In_    const NetPacketRef_t* packetRef,
    _Out_   NetFrameChecksum_t*   checksumOut);

#endif //!__NETD_PACKET_FRAME_H__
