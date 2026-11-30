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
 * Internet checksum (RFC 1071) over bytes and packets, plus the IPv4 and IPv6
 * pseudo-headers.
 *
 * The checksum is the one's complement of the one's complement sum of 16-bit
 * big-endian words. A message with an odd number of bytes is padded with one
 * zero byte at its end. The accumulator keeps a pending byte, so a message can
 * be given in pieces of any size, for example one piece per packet slice.
 * Padding each piece separately would give a wrong result.
 */

#ifndef __NETD_PACKET_CHECKSUM_H__
#define __NETD_PACKET_CHECKSUM_H__

#include "packet.h"

/**
 * @brief State of a checksum in progress.
 */
typedef struct NetChecksum {
    // The folded sum of all completed 16-bit words.
    uint64_t Sum;
    // If HasPending is set, PendingByte is the high byte of a word whose low
    // byte has not been seen yet.
    uint8_t  PendingByte;
    bool     HasPending;
} NetChecksum_t;

/**
 * @brief Starts a new checksum.
 */
__EXTERN void
NetChecksumInit(
    _Out_ NetChecksum_t* checksum);

/**
 * @brief Adds bytes to the checksum. The sum is folded often enough that it
 * cannot overflow, whatever the input length.
 */
__EXTERN void
NetChecksumAddBytes(
    _InOut_ NetChecksum_t* checksum,
    _In_    const void*    data,
    _In_    size_t         length);

/**
 * @brief Adds a range of a packet to the checksum. Both builders and sealed
 * packets are accepted, so a header checksum can be computed before sealing.
 * The bytes are read at once and no pointer into the packet escapes. The whole
 * range is checked before the checksum changes.
 *
 * @return OS_EOK, OS_EBUFFER if the range is outside the packet, or the
 *         resolve errors of the packet reference. The checksum is unchanged
 *         on failure.
 */
__EXTERN oserr_t
NetChecksumAddPacket(
    _In_    NetPacketContext_t*   context,
    _In_    const NetPacketRef_t* packetRef,
    _In_    uint32_t              offset,
    _In_    uint32_t              length,
    _InOut_ NetChecksum_t*        checksum);

/**
 * @brief Starts a checksum from the sum an adapter computed over a received
 * frame (NET_RECEIVE_CHECKSUM_COMPLETE), narrowed to the range a protocol
 * checks. The adapter summed every byte from base to the end of the packet.
 * The bytes from base to offset and those after offset + length, such as the
 * padding of a short frame, are taken out of that sum. The result is the sum
 * of the range alone, as NetChecksumAddPacket would have built it. Add the
 * pseudo-header and check the result with NetChecksumIsValid.
 *
 * @param sum Sum reported by the adapter.
 * @param base Packet offset where the adapter's sum starts, the end of the
 *             Ethernet header.
 * @param offset Start of the range, for example the TCP header. The distance
 *               from base must be even, as it is after an IP header.
 * @param length Length of the range, for example the TCP segment.
 * @param checksumOut Receives the started checksum. Unchanged on failure.
 * @return OS_EOK, OS_EBUFFER if the range lies outside the packet or before
 *         base, OS_EINVALPARAMS for an odd distance from base, or the resolve
 *         errors of the packet reference.
 */
__EXTERN oserr_t
NetChecksumInitFromReceive(
    _In_  NetPacketContext_t*   context,
    _In_  const NetPacketRef_t* packetRef,
    _In_  uint16_t              sum,
    _In_  uint32_t              base,
    _In_  uint32_t              offset,
    _In_  uint32_t              length,
    _Out_ NetChecksum_t*        checksumOut);

/**
 * @brief Adds the IPv4 pseudo-header. It must be added while no odd byte is
 * pending, which is always the case when it is the first thing added.
 *
 * @param source Source address, four bytes in network order.
 * @param destination Destination address, four bytes in network order.
 * @param protocol Upper-layer protocol number. Must already be validated.
 * @param length Length of the upper-layer message in bytes. Must fit 16 bits.
 * @return OS_EOK, OS_EOVERFLOW if length does not fit 16 bits, or
 *         OS_EINVALPARAMS for a missing address or a pending odd byte.
 */
__EXTERN oserr_t
NetChecksumAddPseudoIpv4(
    _InOut_ NetChecksum_t* checksum,
    _In_    const uint8_t* source,
    _In_    const uint8_t* destination,
    _In_    uint8_t        protocol,
    _In_    uint32_t       length);

/**
 * @brief Adds the IPv6 pseudo-header (RFC 8200 section 8.1). Extension headers
 * are not part of the upper-layer length unless the caller includes them.
 *
 * @param source Source address, 16 bytes in network order.
 * @param destination Destination address, 16 bytes in network order.
 * @param protocol Upper-layer protocol number.
 * @param length Upper-layer length in bytes.
 * @return OS_EOK or OS_EINVALPARAMS for a missing address or a pending odd byte.
 */
__EXTERN oserr_t
NetChecksumAddPseudoIpv6(
    _InOut_ NetChecksum_t* checksum,
    _In_    const uint8_t* source,
    _In_    const uint8_t* destination,
    _In_    uint8_t        protocol,
    _In_    uint32_t       length);

/**
 * @brief Computes the checksum of everything added so far, as a host-order
 * 16-bit value. The caller stores it in network byte order. The accumulator is
 * not changed, so more bytes can be added later. When generating, the checksum
 * field must have been zero while summing. A computed zero is returned as zero.
 * Protocols that treat it specially (UDP) handle it themselves.
 */
__EXTERN uint16_t
NetChecksumFinish(
    _In_ const NetChecksum_t* checksum);

/**
 * @brief Tells if the bytes added so far are valid when they include the
 * received checksum field, which is the case when their folded sum is 0xFFFF.
 */
__EXTERN bool
NetChecksumIsValid(
    _In_ const NetChecksum_t* checksum);

#endif //!__NETD_PACKET_CHECKSUM_H__
