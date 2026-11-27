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
 * Fixed-size byte queue. See buffer.h.
 */

#include "buffer.h"

uint32_t
Pl011BufferCount(
    _In_ const Pl011Buffer_t* buffer)
{
    return buffer->Count;
}

uint32_t
Pl011BufferSpace(
    _In_ const Pl011Buffer_t* buffer)
{
    return PL011_BUFFER_SIZE - buffer->Count;
}

oserr_t
Pl011BufferPush(
    _InOut_ Pl011Buffer_t* buffer,
    _In_    uint8_t        value)
{
    if (buffer->Count == PL011_BUFFER_SIZE) {
        return OS_EBUFFER;
    }

    buffer->Data[buffer->Head] = value;
    buffer->Head = (buffer->Head + 1U) & PL011_BUFFER_MASK;
    buffer->Count++;
    return OS_EOK;
}

uint32_t
Pl011BufferWrite(
    _InOut_ Pl011Buffer_t* buffer,
    _In_    const uint8_t* data,
    _In_    uint32_t       length)
{
    uint32_t added = 0;

    while (added < length && Pl011BufferPush(buffer, data[added]) == OS_EOK) {
        added++;
    }
    return added;
}

uint8_t
Pl011BufferPeek(
    _In_ const Pl011Buffer_t* buffer)
{
    return buffer->Data[buffer->Tail];
}

void
Pl011BufferDrop(
    _InOut_ Pl011Buffer_t* buffer)
{
    buffer->Tail = (buffer->Tail + 1U) & PL011_BUFFER_MASK;
    buffer->Count--;
}

uint32_t
Pl011BufferRead(
    _InOut_ Pl011Buffer_t* buffer,
    _Out_   uint8_t*       data,
    _In_    uint32_t       length)
{
    uint32_t taken = 0;

    while (taken < length && buffer->Count != 0) {
        data[taken++] = Pl011BufferPeek(buffer);
        Pl011BufferDrop(buffer);
    }
    return taken;
}
