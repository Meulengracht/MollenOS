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
 * Lists of record indices. See indexlist.h.
 */

#include "indexlist.h"

void
NetIndexListAppend(
    _In_ NetIndexList_t* list,
    _In_ NetIndexLink_t* links,
    _In_ uint32_t        index)
{
    links[index].Previous = list->Tail;
    links[index].Next = NET_SLOT_NONE;
    if (list->Tail == NET_SLOT_NONE) {
        list->Head = index;
    } else {
        links[list->Tail].Next = index;
    }
    list->Tail = index;
}

void
NetIndexListPrepend(
    _In_ NetIndexList_t* list,
    _In_ NetIndexLink_t* links,
    _In_ uint32_t        index)
{
    links[index].Previous = NET_SLOT_NONE;
    links[index].Next = list->Head;
    if (list->Head == NET_SLOT_NONE) {
        list->Tail = index;
    } else {
        links[list->Head].Previous = index;
    }
    list->Head = index;
}

void
NetIndexListRemove(
    _In_ NetIndexList_t* list,
    _In_ NetIndexLink_t* links,
    _In_ uint32_t        index)
{
    uint32_t previous = links[index].Previous;
    uint32_t next = links[index].Next;

    if (previous == NET_SLOT_NONE) {
        list->Head = next;
    } else {
        links[previous].Next = next;
    }
    if (next == NET_SLOT_NONE) {
        list->Tail = previous;
    } else {
        links[next].Previous = previous;
    }
    links[index].Previous = NET_SLOT_NONE;
    links[index].Next = NET_SLOT_NONE;
}
