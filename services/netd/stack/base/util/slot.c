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
 * The free list of slots and the slot table that is built on it. See slot.h
 * for the scheme and the rules of each function.
 */

#include "slot.h"
#include <ddk/utils.h>
#include <stdlib.h>

// Finds the link field of a record, which holds the next free slot.
static uint32_t*
__FreeListLink(
    _In_ const NetSlotFreeList_t* list,
    _In_ uint32_t                 slot)
{
    return (uint32_t*)(list->Records + (size_t)slot * list->RecordSize + list->LinkOffset);
}

void
NetSlotFreeListInit(
    _Out_ NetSlotFreeList_t* list,
    _In_  const char*        name,
    _In_  void*              records,
    _In_  size_t             recordSize,
    _In_  size_t             linkOffset)
{
    list->Name = name;
    list->Head = NET_SLOT_NONE;
    list->Count = 0;
    list->Records = records;
    list->RecordSize = recordSize;
    list->LinkOffset = linkOffset;
}

void
NetSlotFreeListPut(
    _In_ NetSlotFreeList_t* list,
    _In_ uint32_t           slot)
{
    *__FreeListLink(list, slot) = list->Head;
    list->Head = slot;
    list->Count++;
}

bool
NetSlotFreeListTake(
    _In_  NetSlotFreeList_t* list,
    _Out_ uint32_t*          slotOut)
{
    uint32_t  slot = list->Head;
    uint32_t* link;

    if (slot == NET_SLOT_NONE) {
        return false;
    }

    link = __FreeListLink(list, slot);
    list->Head = *link;
    list->Count--;
    *link = NET_SLOT_NONE;
    *slotOut = slot;
    return true;
}

bool
NetSlotFreeListRelease(
    _In_    NetSlotFreeList_t* list,
    _In_    uint32_t           slot,
    _InOut_ uint64_t*          generation)
{
    if (!NetSlotAdvance(generation)) {
        // A retired slot stays off the list, so the table holds one record
        // less from now on.
        WARNING("NET-SLOT: %s slot %u ran out of generations and is retired", list->Name, slot);
        return false;
    }
    NetSlotFreeListPut(list, slot);
    return true;
}

oserr_t
NetSlotTableInit(
    _Out_ NetSlotTable_t* table,
    _In_  const char*     name,
    _In_  uint32_t        capacity,
    _In_  size_t          recordSize)
{
    NetSlotStatus_t* status;
    void*            records;
    uint32_t         i;

    if (table == NULL || name == NULL || recordSize == 0 ||
        capacity == 0 || capacity >= NET_SLOT_NONE) {
        return OS_EINVALPARAMS;
    }

    status = calloc(capacity, sizeof(NetSlotStatus_t));
    if (status == NULL) {
        ERROR("NET-SLOT: failed to allocate %u %s slots", capacity, name);
        return OS_EOOM;
    }

    records = calloc(capacity, recordSize);
    if (records == NULL) {
        ERROR("NET-SLOT: failed to allocate %u %s records", capacity, name);
        free(status);
        return OS_EOOM;
    }

    table->Name = name;
    table->Capacity = capacity;
    table->UsedCount = 0;
    table->Status = status;
    table->Records = records;
    table->RecordSize = recordSize;
    NET_SLOT_FREE_LIST_INIT(&table->Free, name, table->Status, NextFree);

    // Put the slots on the free list back to front, so they are handed out in
    // slot order. Generation zero marks an invalid reference, so slots start
    // above it.
    for (i = capacity; i > 0; i--) {
        table->Status[i - 1].State = NET_SLOT_STATE_FREE;
        table->Status[i - 1].Generation = NET_SLOT_FIRST_GENERATION;
        NetSlotFreeListPut(&table->Free, i - 1);
    }
    return OS_EOK;
}

void
NetSlotTableDestroy(
    _In_ NetSlotTable_t* table)
{
    free(table->Records);
    free(table->Status);
    table->Records = NULL;
    table->RecordSize = 0;
    table->Status = NULL;
    table->Capacity = 0;
    table->UsedCount = 0;
    // An empty list, so NetSlotTableHasFree and NetSlotTableTake find nothing.
    NetSlotFreeListInit(&table->Free, table->Name, NULL, 0, 0);
}

oserr_t
NetSlotTableTake(
    _In_  NetSlotTable_t* table,
    _Out_ uint32_t*       slotOut,
    _Out_ uint64_t*       generationOut)
{
    NetSlotStatus_t* status;
    uint32_t         slot;

    if (!NetSlotFreeListTake(&table->Free, &slot)) {
        return OS_EBUSY;
    }

    status = &table->Status[slot];
    table->UsedCount++;
    status->State = NET_SLOT_STATE_USED;

    *slotOut = slot;
    *generationOut = status->Generation;
    return OS_EOK;
}

void
NetSlotTableRelease(
    _In_ NetSlotTable_t* table,
    _In_ uint32_t        slot)
{
    NetSlotStatus_t* status;

    if (!NetSlotTableIsUsed(table, slot)) {
        ERROR("NET-SLOT: %s slot %u was released but is not in use", table->Name, slot);
        return;
    }

    status = &table->Status[slot];
    table->UsedCount--;
    // A slot that ran out of generations stays off the free list, which the
    // list logs. The table holds one record less from now on.
    if (!NetSlotFreeListRelease(&table->Free, slot, &status->Generation)) {
        status->State = NET_SLOT_STATE_RETIRED;
        return;
    }
    status->State = NET_SLOT_STATE_FREE;
}
