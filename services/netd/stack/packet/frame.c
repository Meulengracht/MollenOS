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
 * Frame implementation. Every function checks its whole range before it
 * copies the first byte, and Length changes only after the copy worked. A
 * failed call can therefore never make stale bytes of the buffer part of the
 * frame.
 */

#include <string.h>

#include "frame.h"
#include "packet-private.h"

// Size in bytes of the checksum field of a checksum request.
#define __CHECKSUM_FIELD_SIZE 2U

// Tells if length bytes at bytes share any byte with the buffer of the frame.
// The whole buffer up to Limit counts, not only the written part. The caller
// has checked length against the frame, so the end of the range cannot wrap
// around.
static bool
__IsInsideBuffer(
    _In_ const NetFrame_t* frame,
    _In_ const uint8_t*    bytes,
    _In_ uint32_t          length)
{
    uintptr_t bufferStart = (uintptr_t)frame->Data;
    uintptr_t bufferEnd = bufferStart + frame->Limit;
    uintptr_t bytesStart = (uintptr_t)bytes;
    uintptr_t bytesEnd = bytesStart + length;

    return bytesStart < bufferEnd && bufferStart < bytesEnd;
}

// Tells if length bytes at bytes can be copied into the frame: they exist
// and lie outside its buffer. length is nonzero and at most Limit.
static bool
__IsCopySourceValid(
    _In_ const NetFrame_t* frame,
    _In_ const uint8_t*    bytes,
    _In_ uint32_t          length)
{
    return bytes != NULL && !__IsInsideBuffer(frame, bytes, length);
}

oserr_t
NetFrameInit(
    _Out_ NetFrame_t* frame,
    _In_  uint8_t*    data,
    _In_  uint32_t    limit,
    _In_  uint64_t    record)
{
    if (frame == NULL || data == NULL || limit == 0) {
        return OS_EINVALPARAMS;
    }

    *frame = (NetFrame_t) {
        .Data = data,
        .Limit = limit,
        .Length = 0,
        .Record = record
    };
    return OS_EOK;
}

oserr_t
NetFrameAppend(
    _InOut_ NetFrame_t*    frame,
    _In_    const uint8_t* bytes,
    _In_    uint32_t       length)
{
    if (!NetFrameIsOpen(frame)) {
        return OS_EINVALPARAMS;
    }
    if (length > NetFrameGetRemaining(frame)) {
        return OS_EBUFFER;
    }
    if (length == 0) {
        return OS_EOK;
    }
    if (!__IsCopySourceValid(frame, bytes, length)) {
        return OS_EINVALPARAMS;
    }

    memcpy(&frame->Data[frame->Length], bytes, length);
    frame->Length += length;
    return OS_EOK;
}

oserr_t
NetFrameAppendPacket(
    _In_    NetPacketContext_t*   context,
    _InOut_ NetFrame_t*           frame,
    _In_    const NetPacketRef_t* packetRef,
    _In_    uint32_t              offset,
    _In_    uint32_t              length)
{
    oserr_t oserr;

    if (!NetFrameIsOpen(frame)) {
        return OS_EINVALPARAMS;
    }

    // NetPacketCopyTo checks the packet and its range, and refuses a packet
    // whose storage overlaps the buffer. It is given the room that is left as
    // the capacity, so it also refuses a range that passes the limit. If it
    // fails after some bytes were copied, those bytes lie past Length and are
    // not part of the frame.
    oserr = NetPacketCopyTo(
        context,
        packetRef,
        offset,
        length,
        &frame->Data[frame->Length],
        NetFrameGetRemaining(frame)
    );
    if (oserr != OS_EOK) {
        return oserr;
    }
    frame->Length += length;
    return OS_EOK;
}

oserr_t
NetFrameWrite(
    _InOut_ NetFrame_t*    frame,
    _In_    uint32_t       offset,
    _In_    const uint8_t* bytes,
    _In_    uint32_t       length)
{
    if (!NetFrameIsOpen(frame)) {
        return OS_EINVALPARAMS;
    }
    // Only bytes that were appended can be replaced, so the range ends at or
    // before Length.
    if (!NetRangeFits(frame->Length, offset, length)) {
        return OS_EBUFFER;
    }
    if (length == 0) {
        return OS_EOK;
    }
    if (!__IsCopySourceValid(frame, bytes, length)) {
        return OS_EINVALPARAMS;
    }

    memcpy(&frame->Data[offset], bytes, length);
    return OS_EOK;
}

oserr_t
NetFrameSetChecksum(
    _InOut_ NetFrame_t* frame,
    _In_    uint32_t    start,
    _In_    uint32_t    offset,
    _In_    bool        udp)
{
    if (!NetFrameIsOpen(frame) || start == 0) {
        return OS_EINVALPARAMS;
    }
    if (frame->Checksum.Start != 0) {
        return OS_EEXISTS;
    }

    // The checksum field holds the pseudo-header sum of the transport, so it
    // must be among the written bytes. The checks are written without sums
    // that could wrap around.
    if (start > frame->Length || offset > frame->Length - start ||
        frame->Length - start - offset < __CHECKSUM_FIELD_SIZE) {
        return OS_EBUFFER;
    }
    // Both values are below Length here. They must also fit the 16 bits of the
    // request.
    if (start > UINT16_MAX || offset > UINT16_MAX) {
        return OS_EBUFFER;
    }

    frame->Checksum = (NetFrameChecksum_t) {
        .Start = (uint16_t)start,
        .Offset = (uint16_t)offset,
        .Udp = udp
    };
    return OS_EOK;
}
