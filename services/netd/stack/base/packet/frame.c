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

#include <ddk/utils.h>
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

// Takes a block of a pool for a packet and makes it the only slice of the
// packet. The slice is empty and only holds the reference on the block, so
// releasing the packet also gives the block back. The caller has checked that
// the pool has a block left.
static oserr_t
__AttachBlock(
    _In_  NetPacketContext_t* context,
    _In_  NetPacket_t*        packet,
    _In_  uint32_t            blockPool,
    _Out_ NetStorage_t**      storageOut)
{
    NetStorage_t* storage;
    uint32_t      slot;
    oserr_t       oserr;

    oserr = NetStorageTakeBlock(context, blockPool, packet->Class, &slot);
    if (oserr != OS_EOK) {
        return oserr;
    }

    storage = &context->Storage[slot];
    storage->References = 1;
    packet->Slices[0] = (NetPacketSlice_t) {
        .Storage = slot,
        .Generation = storage->Generation,
        .Offset = 0,
        .Length = 0
    };
    packet->SliceCount = 1;
    *storageOut = storage;
    return OS_EOK;
}

oserr_t
NetFrameOpenPacket(
    _In_  NetPacketContext_t* context,
    _In_  uint32_t            limit,
    _Out_ NetFrame_t*         frameOut,
    _Out_ NetPacketRef_t*     packetOut)
{
    NetPacketRef_t ref = NET_PACKET_REF_INVALID;
    NetPacket_t*   packet;
    NetStorage_t*  storage;
    uint32_t       blockPool;
    oserr_t        oserr;

    if (frameOut == NULL) {
        return OS_EINVALPARAMS;
    }
    memset(frameOut, 0, sizeof(*frameOut));

    if (context == NULL || packetOut == NULL || NetPacketRefIsValid(packetOut) || limit == 0) {
        return OS_EINVALPARAMS;
    }
    if (limit > context->Config.MaxPacketBytes) {
        return OS_EBUFFER;
    }

    // The pool is checked before the descriptor is taken, so a full pool
    // changes nothing.
    blockPool = NetStorageSelectBlockPool(context, limit);
    if (blockPool == NET_SLOT_NONE) {
        return OS_EBUFFER;
    }
    if (NetStorageGetAvailableBlocks(context, blockPool, NET_PACKET_CLASS_DATA) == 0) {
        return OS_EBUSY;
    }

    oserr = NetPacketAllocate(context, NET_PACKET_FRAME_OPEN, NET_PACKET_CLASS_DATA, &packet, &ref);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = __AttachBlock(context, packet, blockPool, &storage);
    if (oserr != OS_EOK) {
        ERROR("NET-FRAME: taking a block for a frame of %u bytes failed: %u", limit, oserr);
        NetPacketDiscard(context, &ref, "NET-FRAME", "the packet of a frame without a block");
        return oserr;
    }

    oserr = NetFrameInit(frameOut, storage->Data, limit, storage->Generation);
    if (oserr != OS_EOK) {
        ERROR("NET-FRAME: starting a frame of %u bytes in a packet failed: %u", limit, oserr);
        NetPacketDiscard(context, &ref, "NET-FRAME", "the packet of a frame that did not start");
        return oserr;
    }
    *packetOut = ref;
    return OS_EOK;
}

oserr_t
NetFrameSealPacket(
    _In_    NetPacketContext_t*   context,
    _InOut_ NetFrame_t*           frame,
    _In_    const NetPacketRef_t* packetRef,
    _Out_   NetFrameChecksum_t*   checksumOut)
{
    NetPacket_t*  packet;
    NetStorage_t* storage;
    uint32_t      length;
    oserr_t       oserr;

    if (!NetFrameIsOpen(frame) || checksumOut == NULL) {
        return OS_EINVALPARAMS;
    }

    oserr = NetPacketResolveInState(context, packetRef, NET_PACKET_FRAME_OPEN, &packet);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = NetPacketResolveSlice(context, &packet->Slices[0], &storage);
    if (oserr != OS_EOK) {
        return oserr;
    }

    // The length of another frame would make bytes part of the packet that
    // were never written to it. The generation also tells a frame of an
    // earlier use of the same block apart.
    if (frame->Data != storage->Data || frame->Record != storage->Generation) {
        return OS_EINVALPARAMS;
    }

    length = NetFrameGetLength(frame);
    if (length == 0) {
        return OS_EINVALPARAMS;
    }

    // The written bytes become the packet. From here it is a builder like any
    // other, and the normal seal checks it and makes its block read-only.
    storage->InitEnd = length;
    packet->Slices[0].Length = length;
    packet->Length = length;
    packet->State = NET_PACKET_BUILDING;
    oserr = NetPacketSeal(context, packetRef);
    if (oserr != OS_EOK) {
        ERROR("NET-FRAME: sealing a frame of %u bytes failed: %u", length, oserr);
        return oserr;
    }

    *checksumOut = *NetFrameGetChecksum(frame);
    memset(frame, 0, sizeof(*frame));
    return OS_EOK;
}
