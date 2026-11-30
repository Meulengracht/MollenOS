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
 * Lists of record indices.
 *
 * Several parts of the stack keep their records in a fixed array and put them
 * in lists by index. Such a list needs no memory of its own, so adding a record
 * to a list can never fail.
 *
 * A list is a head and a tail (NetIndexList_t). The links between the records
 * are kept in a link array (NetIndexLink_t) that has one entry per record and
 * is indexed like the records. A record can be in one list per link array at a
 * time. Two lists may share a link array if no record is ever in both, and a
 * record that can be in two lists at once needs a link array for each.
 *
 * To walk a list, start at Head and follow Next until NET_SLOT_NONE:
 *
 *   for (i = list->Head; i != NET_SLOT_NONE; i = links[i].Next) { ... }
 *
 * Nothing here takes a lock or checks if a record is in the list it is removed
 * from. The caller keeps track of that.
 */

#ifndef __NETD_UTIL_INDEXLIST_H__
#define __NETD_UTIL_INDEXLIST_H__

#include "slot.h"

/**
 * @brief The place of one record in a list. Both are NET_SLOT_NONE at the ends
 * of the list. They are not read while the record is in no list.
 */
typedef struct NetIndexLink {
    uint32_t Previous;
    uint32_t Next;
} NetIndexLink_t;

/**
 * @brief The first and last record of a list. Both are NET_SLOT_NONE while the
 * list is empty.
 */
typedef struct NetIndexList {
    uint32_t Head;
    uint32_t Tail;
} NetIndexList_t;

/**
 * @brief Sets up an empty list.
 */
static inline void
NetIndexListInit(
    _Out_ NetIndexList_t* list)
{
    list->Head = NET_SLOT_NONE;
    list->Tail = NET_SLOT_NONE;
}

/**
 * @return true if the list holds no record.
 */
static inline bool
NetIndexListIsEmpty(
    _In_ const NetIndexList_t* list)
{
    return list->Head == NET_SLOT_NONE;
}

/**
 * @brief Adds a record at the end of a list.
 *
 * @param links Link array of the list.
 * @param index Record to add. It must not be in a list that uses this link
 *              array.
 */
__EXTERN void
NetIndexListAppend(
    _In_ NetIndexList_t* list,
    _In_ NetIndexLink_t* links,
    _In_ uint32_t        index);

/**
 * @brief Adds a record at the start of a list.
 *
 * @param links Link array of the list.
 * @param index Record to add. It must not be in a list that uses this link
 *              array.
 */
__EXTERN void
NetIndexListPrepend(
    _In_ NetIndexList_t* list,
    _In_ NetIndexLink_t* links,
    _In_ uint32_t        index);

/**
 * @brief Takes a record out of a list, from any position.
 *
 * @param links Link array of the list.
 * @param index Record to remove. It must be in this list.
 */
__EXTERN void
NetIndexListRemove(
    _In_ NetIndexList_t* list,
    _In_ NetIndexLink_t* links,
    _In_ uint32_t        index);

#endif //!__NETD_UTIL_INDEXLIST_H__
