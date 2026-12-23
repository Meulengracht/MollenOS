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
 * The byte ranges a record holds ahead of RCV.NXT (design section 1).
 *
 * Text that arrives out of order is written into the free room of the
 * receive buffer at the place it will have, but it is not readable yet. The
 * record only keeps where that text lies: a short list of ranges of sequence
 * numbers, sorted and never touching each other, so each gap between two
 * ranges is a gap in the text. When the text before the first range arrives,
 * NetTcpHeldJoin takes the ranges that now follow it in order off the list,
 * and the caller makes all of it readable at once.
 *
 * The list has NET_TCP_MAX_HELD_RANGES places and no storage beyond them. When
 * it is full, text closer to RCV.NXT wins: a range past every held range is
 * not kept, and a range between them makes the furthest range be forgotten.
 * Forgetting a range costs nothing but the retransmission of its text, since
 * its bytes in the buffer are simply written again later.
 */

#include "tcp-private.h"

// Removes count ranges from the list, starting at index.
static void
__RemoveRanges(
    _In_ NetTcpRecord_t* record,
    _In_ uint32_t        index,
    _In_ uint32_t        count)
{
    uint32_t i;

    for (i = index; i + count < record->HeldCount; i++) {
        record->Held[i] = record->Held[i + count];
    }
    record->HeldCount -= count;
}

// Opens a place at index and puts the range there. The list must have room.
static void
__InsertRange(
    _In_ NetTcpRecord_t* record,
    _In_ uint32_t        index,
    _In_ uint32_t        first,
    _In_ uint32_t        end)
{
    uint32_t i;

    for (i = record->HeldCount; i > index; i--) {
        record->Held[i] = record->Held[i - 1];
    }
    record->Held[index].First = first;
    record->Held[index].End = end;
    record->HeldCount++;
}

// Forgets the range furthest from RCV.NXT. A FIN held at its end goes with
// it, since the text before that FIN is no longer kept.
static void
__ForgetLastRange(
    _In_ NetTcpRecord_t* record)
{
    const NetTcpHeldRange_t* last = &record->Held[record->HeldCount - 1];

    if (record->PeerFin == NET_TCP_PEER_FIN_HELD && record->PeerFinSequence == last->End) {
        record->PeerFin = NET_TCP_PEER_FIN_NONE;
    }
    record->HeldCount--;
}

enum NetTcpHeldResult
NetTcpHeldInsert(
    _In_ NetTcpRecord_t* record,
    _In_ uint32_t        first,
    _In_ uint32_t        end)
{
    uint32_t joinFirst;
    uint32_t joinEnd;
    uint32_t start;
    uint32_t stop;

    // start is the first range that ends at or after first, so every range
    // before it lies wholly before the new one and does not touch it.
    for (start = 0; start < record->HeldCount; start++) {
        if (NetTcpSequenceIsAtOrAfter(record->Held[start].End, first)) {
            break;
        }
    }
    if (start < record->HeldCount && NetTcpSequenceIsBeforeOrAt(record->Held[start].First, first) &&
        NetTcpSequenceIsAtOrAfter(record->Held[start].End, end)) {
        return NET_TCP_HELD_COVERED;
    }

    // stop is the first range that starts after end. The ranges from start
    // up to stop overlap or touch the new one and join it.
    for (stop = start; stop < record->HeldCount; stop++) {
        if (NetTcpSequenceIsAfter(record->Held[stop].First, end)) {
            break;
        }
    }
    if (stop > start) {
        joinFirst = NetTcpSequenceIsBefore(record->Held[start].First, first) ? record->Held[start].First : first;
        joinEnd = NetTcpSequenceLatest(record->Held[stop - 1].End, end);
        __RemoveRanges(record, start + 1, stop - start - 1);
        record->Held[start].First = joinFirst;
        record->Held[start].End = joinEnd;
        return NET_TCP_HELD_ADDED;
    }

    // The range joins nothing and needs a place of its own.
    if (record->HeldCount < NET_TCP_MAX_HELD_RANGES) {
        __InsertRange(record, start, first, end);
        return NET_TCP_HELD_ADDED;
    }
    if (start == record->HeldCount) {
        return NET_TCP_HELD_FULL;
    }
    __ForgetLastRange(record);
    __InsertRange(record, start, first, end);
    return NET_TCP_HELD_REPLACED;
}

uint32_t
NetTcpHeldJoin(
    _In_ NetTcpRecord_t* record,
    _In_ uint32_t        next)
{
    uint32_t taken = 0;

    // The ranges are sorted, so the ones that join are at the front. A range
    // that lies wholly before next was sent again in order, and goes too.
    while (taken < record->HeldCount && NetTcpSequenceIsBeforeOrAt(record->Held[taken].First, next)) {
        next = NetTcpSequenceLatest(next, record->Held[taken].End);
        taken++;
    }
    __RemoveRanges(record, 0, taken);
    return next;
}
