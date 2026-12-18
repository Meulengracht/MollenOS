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
 * Cursor implementation. Every operation resolves the packet reference once and
 * then walks its slices, with no table lookup per byte.
 */

#include "cursor.h"
#include "packet-private.h"
#include <ddk/byteorder.h>
#include <string.h>

// Resolves the packet of a cursor and checks the cursor still fits the packet.
static oserr_t
__ResolveCursor(
    _In_  const NetCursor_t* cursor,
    _Out_ NetPacket_t**      packetOut)
{
    NetPacket_t* packet;
    oserr_t      oserr = NetPacketResolve(cursor->Context, &cursor->Packet, &packet);
    if (oserr != OS_EOK) {
        return oserr;
    }
    // A sealed packet never changes length, so this only fails for a cursor
    // that was not initialized by NetCursorInit.
    if (packet->State != NET_PACKET_SEALED || cursor->Limit > packet->Length) {
        return OS_EINVALPARAMS;
    }
    *packetOut = packet;
    return OS_EOK;
}

oserr_t
NetCursorInit(
    _In_  NetPacketContext_t*   context,
    _In_  const NetPacketRef_t* packetRef,
    _In_  uint32_t              offset,
    _In_  uint32_t              length,
    _Out_ NetCursor_t*          cursorOut)
{
    NetPacket_t* packet;
    oserr_t      oserr;

    if (cursorOut == NULL) {
        return OS_EINVALPARAMS;
    }
    oserr = NetPacketResolve(context, packetRef, &packet);
    if (oserr != OS_EOK) {
        return oserr;
    }
    if (packet->State != NET_PACKET_SEALED) {
        return OS_EINVALPARAMS;
    }
    if (!NetRangeFits(packet->Length, offset, length)) {
        return OS_EBUFFER;
    }

    cursorOut->Context = context;
    cursorOut->Packet = *packetRef;
    cursorOut->Limit = offset + length;
    cursorOut->Position = offset;
    cursorOut->SliceIndex = 0;
    cursorOut->SliceStart = 0;
    return OS_EOK;
}

oserr_t
NetCursorSkip(
    _InOut_ NetCursor_t* cursor,
    _In_    uint32_t     length)
{
    if (length > NetCursorGetRemaining(cursor)) {
        return OS_EBUFFER;
    }
    cursor->Position += length;
    return OS_EOK;
}

oserr_t
NetCursorLimit(
    _InOut_ NetCursor_t* cursor,
    _In_    uint32_t     length)
{
    if (length > NetCursorGetRemaining(cursor)) {
        return OS_EBUFFER;
    }
    cursor->Limit = cursor->Position + length;
    return OS_EOK;
}

oserr_t
NetCursorRead(
    _InOut_ NetCursor_t* cursor,
    _Out_   void*        destination,
    _In_    uint32_t     length)
{
    NetPacketSliceHint_t hint;
    NetPacket_t*         packet;
    uint8_t*             out = destination;
    uint32_t             position;
    uint32_t             end;
    oserr_t              oserr;

    // The size is checked first. Reading never starts for a range that is
    // not fully available.
    if (length > NetCursorGetRemaining(cursor)) {
        return OS_EBUFFER;
    }
    if (length == 0) {
        return OS_EOK;
    }
    if (destination == NULL) {
        return OS_EINVALPARAMS;
    }
    oserr = __ResolveCursor(cursor, &packet);
    if (oserr != OS_EOK) {
        return oserr;
    }

    hint.Index = cursor->SliceIndex;
    hint.Start = cursor->SliceStart;
    position = cursor->Position;
    end = position + length;
    while (position < end) {
        const uint8_t* data;
        uint32_t       span;

        oserr = NetPacketSpanAt(cursor->Context, packet, position, end, &hint, &data, &span);
        if (oserr != OS_EOK) {
            return oserr;
        }
        memcpy(out, data, span);
        out += span;
        position += span;
    }

    cursor->Position = position;
    cursor->SliceIndex = hint.Index;
    cursor->SliceStart = hint.Start;
    return OS_EOK;
}

oserr_t
NetCursorReadU8(
    _InOut_ NetCursor_t* cursor,
    _Out_   uint8_t*     valueOut)
{
    return NetCursorRead(cursor, valueOut, 1);
}

oserr_t
NetCursorReadBe16(
    _InOut_ NetCursor_t* cursor,
    _Out_   uint16_t*    valueOut)
{
    uint8_t bytes[2];
    oserr_t oserr = NetCursorRead(cursor, bytes, sizeof(bytes));
    if (oserr != OS_EOK) {
        return oserr;
    }
    *valueOut = DDKReadBe16(bytes);
    return OS_EOK;
}

oserr_t
NetCursorReadBe32(
    _InOut_ NetCursor_t* cursor,
    _Out_   uint32_t*    valueOut)
{
    uint8_t bytes[4];
    oserr_t oserr = NetCursorRead(cursor, bytes, sizeof(bytes));
    if (oserr != OS_EOK) {
        return oserr;
    }
    *valueOut = DDKReadBe32(bytes);
    return OS_EOK;
}

oserr_t
NetCursorGetSpan(
    _InOut_ NetCursor_t*    cursor,
    _Out_   const uint8_t** dataOut,
    _Out_   uint32_t*       lengthOut)
{
    NetPacketSliceHint_t hint;
    NetPacket_t*         packet;
    oserr_t              oserr;

    *dataOut = NULL;
    *lengthOut = 0;
    if (NetCursorGetRemaining(cursor) == 0) {
        return OS_EOK;
    }
    oserr = __ResolveCursor(cursor, &packet);
    if (oserr != OS_EOK) {
        return oserr;
    }

    hint.Index = cursor->SliceIndex;
    hint.Start = cursor->SliceStart;
    oserr = NetPacketSpanAt(cursor->Context, packet, cursor->Position, cursor->Limit, &hint, dataOut, lengthOut);
    if (oserr != OS_EOK) {
        *dataOut = NULL;
        *lengthOut = 0;
        return oserr;
    }
    cursor->SliceIndex = hint.Index;
    cursor->SliceStart = hint.Start;
    return OS_EOK;
}
