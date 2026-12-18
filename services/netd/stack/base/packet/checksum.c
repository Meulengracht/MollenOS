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
 * Reference Internet checksum. It reads one byte pair at a time, with no
 * unaligned loads and no reads beyond the given range. Faster loops can be added
 * later, but only if they match this one for every alignment and split.
 */

#include "checksum.h"
#include "packet-private.h"
#include "../types/netaddr.h"
#include <ddk/byteorder.h>
#include <string.h>

// The largest number of bytes summed before folding. Each word adds at most
// 0xFFFF, so this many bytes cannot overflow the 64-bit sum even with an
// unfolded value from the previous chunk.
#define __CHUNK_BYTES 65536

// IPv4 pseudo-header: source, destination, zero, protocol, 16-bit length.
#define __PSEUDO_IPV4_OFFSET_ZERO     (NET_IPV4_SIZE * 2)
#define __PSEUDO_IPV4_OFFSET_PROTOCOL (NET_IPV4_SIZE * 2 + 1)
#define __PSEUDO_IPV4_OFFSET_LENGTH   (NET_IPV4_SIZE * 2 + 2)
#define __PSEUDO_IPV4_SIZE            (NET_IPV4_SIZE * 2 + 4)

// IPv6 pseudo-header: source, destination, 32-bit length, three zero bytes and
// the next header value.
#define __PSEUDO_IPV6_OFFSET_LENGTH      (NET_IPV6_SIZE * 2)
#define __PSEUDO_IPV6_OFFSET_ZERO        (NET_IPV6_SIZE * 2 + 4)
#define __PSEUDO_IPV6_OFFSET_NEXT_HEADER (NET_IPV6_SIZE * 2 + 7)
#define __PSEUDO_IPV6_SIZE               (NET_IPV6_SIZE * 2 + 8)

// Folds carries back into the low 16 bits (end-around carry).
static uint64_t
__Fold(
    _In_ uint64_t sum)
{
    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    return sum;
}

void
NetChecksumInit(
    _Out_ NetChecksum_t* checksum)
{
    memset(checksum, 0, sizeof(NetChecksum_t));
}

void
NetChecksumAddBytes(
    _InOut_ NetChecksum_t* checksum,
    _In_    const void*    data,
    _In_    size_t         length)
{
    const uint8_t* bytes = data;

    if (length == 0) {
        return;
    }

    // Complete the word that the previous piece left open.
    if (checksum->HasPending) {
        checksum->Sum += ((uint64_t)checksum->PendingByte << 8) | bytes[0];
        checksum->HasPending = false;
        bytes++;
        length--;
    }

    while (length >= 2) {
        size_t chunk = length < __CHUNK_BYTES ? length : __CHUNK_BYTES;
        size_t i;

        // Only whole words are summed here. An odd tail waits for more input.
        chunk &= ~(size_t)1;
        for (i = 0; i < chunk; i += 2) {
            checksum->Sum += ((uint64_t)bytes[i] << 8) | bytes[i + 1];
        }
        checksum->Sum = __Fold(checksum->Sum);
        bytes += chunk;
        length -= chunk;
    }

    if (length == 1) {
        checksum->PendingByte = bytes[0];
        checksum->HasPending = true;
    }
    checksum->Sum = __Fold(checksum->Sum);
}

oserr_t
NetChecksumAddPacket(
    _In_    NetPacketContext_t*   context,
    _In_    const NetPacketRef_t* packetRef,
    _In_    uint32_t              offset,
    _In_    uint32_t              length,
    _InOut_ NetChecksum_t*        checksum)
{
    NetPacketSliceHint_t hint = { 0, 0 };
    NetChecksum_t        working = *checksum;
    NetPacket_t*         packet;
    uint32_t             end;
    oserr_t              oserr;

    oserr = NetPacketResolve(context, packetRef, &packet);
    if (oserr != OS_EOK) {
        return oserr;
    }
    if (!NetRangeFits(packet->Length, offset, length)) {
        return OS_EBUFFER;
    }

    // The sum is built in a copy, so a failure while walking the packet cannot
    // leave the caller's checksum half updated.
    end = offset + length;
    while (offset < end) {
        const uint8_t* data;
        uint32_t       span;

        oserr = NetPacketSpanAt(context, packet, offset, end, &hint, &data, &span);
        if (oserr != OS_EOK) {
            return oserr;
        }
        NetChecksumAddBytes(&working, data, span);
        offset += span;
    }

    *checksum = working;
    return OS_EOK;
}

oserr_t
NetChecksumAddPseudoIpv4(
    _InOut_ NetChecksum_t* checksum,
    _In_    const uint8_t* source,
    _In_    const uint8_t* destination,
    _In_    uint8_t        protocol,
    _In_    uint32_t       length)
{
    uint8_t header[__PSEUDO_IPV4_SIZE];

    if (source == NULL || destination == NULL || checksum->HasPending) {
        return OS_EINVALPARAMS;
    }
    if (length > UINT16_MAX) {
        return OS_EOVERFLOW;
    }

    memcpy(&header[0], source, NET_IPV4_SIZE);
    memcpy(&header[NET_IPV4_SIZE], destination, NET_IPV4_SIZE);
    header[__PSEUDO_IPV4_OFFSET_ZERO] = 0;
    header[__PSEUDO_IPV4_OFFSET_PROTOCOL] = protocol;
    DDKWriteBe16(&header[__PSEUDO_IPV4_OFFSET_LENGTH], (uint16_t)length);
    NetChecksumAddBytes(checksum, header, sizeof(header));
    return OS_EOK;
}

oserr_t
NetChecksumAddPseudoIpv6(
    _InOut_ NetChecksum_t* checksum,
    _In_    const uint8_t* source,
    _In_    const uint8_t* destination,
    _In_    uint8_t        protocol,
    _In_    uint32_t       length)
{
    uint8_t header[__PSEUDO_IPV6_SIZE];

    if (source == NULL || destination == NULL || checksum->HasPending) {
        return OS_EINVALPARAMS;
    }

    memcpy(&header[0], source, NET_IPV6_SIZE);
    memcpy(&header[NET_IPV6_SIZE], destination, NET_IPV6_SIZE);
    DDKWriteBe32(&header[__PSEUDO_IPV6_OFFSET_LENGTH], length);
    memset(&header[__PSEUDO_IPV6_OFFSET_ZERO], 0, __PSEUDO_IPV6_OFFSET_NEXT_HEADER - __PSEUDO_IPV6_OFFSET_ZERO);
    header[__PSEUDO_IPV6_OFFSET_NEXT_HEADER] = protocol;
    NetChecksumAddBytes(checksum, header, sizeof(header));
    return OS_EOK;
}

// Folds the sum, including a pending byte padded with a zero low byte. This is
// the only place the padding is applied, at the end of the whole message.
static uint64_t
__FoldedSum(
    _In_ const NetChecksum_t* checksum)
{
    uint64_t sum = checksum->Sum;

    if (checksum->HasPending) {
        sum += (uint64_t)checksum->PendingByte << 8;
    }
    return __Fold(sum);
}

oserr_t
NetChecksumInitFromReceive(
    _In_  NetPacketContext_t*   context,
    _In_  const NetPacketRef_t* packetRef,
    _In_  uint16_t              sum,
    _In_  uint32_t              base,
    _In_  uint32_t              offset,
    _In_  uint32_t              length,
    _Out_ NetChecksum_t*        checksumOut)
{
    NetChecksum_t outside;
    NetPacket_t*  packet;
    uint32_t      tail;
    oserr_t       oserr;

    oserr = NetPacketResolve(context, packetRef, &packet);
    if (oserr != OS_EOK) {
        return oserr;
    }
    if (offset < base || !NetRangeFits(packet->Length, offset, length)) {
        return OS_EBUFFER;
    }
    if ((offset - base) & 1) {
        return OS_EINVALPARAMS;
    }

    // Sum the bytes outside the range the same way the adapter did, starting
    // at base. The part in front has an even length. The part after the range
    // may start in the middle of a word, so a zero high byte is put in front
    // of it to keep its bytes in the adapter's word positions.
    NetChecksumInit(&outside);
    oserr = NetChecksumAddPacket(context, packetRef, base, offset - base, &outside);
    if (oserr != OS_EOK) {
        return oserr;
    }

    tail = offset + length;
    if ((tail - base) & 1) {
        outside.PendingByte = 0;
        outside.HasPending = true;
    }
    oserr = NetChecksumAddPacket(context, packetRef, tail, packet->Length - tail, &outside);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // One's complement subtraction is the addition of the inverted value.
    NetChecksumInit(checksumOut);
    checksumOut->Sum = __Fold((uint64_t)sum + (~__FoldedSum(&outside) & 0xFFFF));
    return OS_EOK;
}

uint16_t
NetChecksumFinish(
    _In_ const NetChecksum_t* checksum)
{
    return (uint16_t)(~__FoldedSum(checksum) & 0xFFFF);
}

bool
NetChecksumIsValid(
    _In_ const NetChecksum_t* checksum)
{
    return __FoldedSum(checksum) == 0xFFFF;
}
