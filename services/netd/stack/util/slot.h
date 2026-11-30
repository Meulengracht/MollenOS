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
 * Slots with generations.
 *
 * The tables of the stack keep their records in fixed arrays. A record is named
 * by its index in the array (the slot) and by a generation, which is a number
 * that changes every time the slot is given to a new record. A reference that
 * was made for an earlier record then no longer matches, so it can never reach
 * the record that uses the slot now. These helpers hold the parts of that
 * scheme that are the same in every table.
 *
 * NetSlotTable_t keeps this for a whole table: the array of records, which
 * slots are in use, the generation of each slot and the list of free slots.
 * NetSlotIsInRange and NetSlotAdvance are the single steps, for a table whose
 * records carry more states than free and used and therefore keep the
 * generation themselves. Such a table keeps its free slots in a
 * NetSlotFreeList_t. The slot table keeps its own free slots in one too, so
 * the list is implemented once.
 *
 * Nothing here takes a lock. A slot table or a free list is used by one
 * thread, or under the lock of the table it belongs to.
 */

#ifndef __NETD_UTIL_SLOT_H__
#define __NETD_UTIL_SLOT_H__

#include <os/osdefs.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Means "no slot". It ends a free list or a chain of slots and is never a valid
// index, so a table can hold at most NET_SLOT_NONE slots.
#define NET_SLOT_NONE UINT32_MAX

// The generation a slot starts with. Zero is never used, which makes a zeroed
// reference invalid.
#define NET_SLOT_FIRST_GENERATION 1ULL

/**
 * @brief Tells if a reference can name a record of a table at all. It checks
 * the generation and the range of the slot, and must pass before the slot is
 * used as an index. The caller then compares the generation with the one that
 * is stored in the slot.
 *
 * @param slot       Slot of the reference.
 * @param generation Generation of the reference.
 * @param capacity   Number of slots in the table.
 */
static inline bool
NetSlotIsInRange(
    _In_ uint32_t slot,
    _In_ uint64_t generation,
    _In_ uint32_t capacity)
{
    return generation != 0 && slot < capacity;
}

/**
 * @brief Gives a slot that was just freed its next generation, so every
 * reference to the old record turns stale.
 *
 * @return true if the slot can be used again. false if it has run out of
 *         generations. The generation is then unchanged and the caller must
 *         retire the slot, which means it never goes back on the free list.
 */
static inline bool
NetSlotAdvance(
    _InOut_ uint64_t* generation)
{
    if (*generation == UINT64_MAX) {
        return false;
    }
    (*generation)++;
    return true;
}

/**
 * @brief The free slots of a table. The slot that was released last is taken
 * first. A table whose records keep their generation themselves uses it
 * directly, and NetSlotTable_t uses it for its own slots.
 *
 * The list has no memory of its own. Every record has a uint32_t field that
 * holds the next free slot while the record is free, and the list is told
 * where the records are and where that field is in a record. Several lists
 * may share one array of records, as long as a record is only ever put on one
 * of them.
 */
typedef struct NetSlotFreeList {
    // What the records are, for example "packet descriptor". Only used in log
    // messages.
    const char* Name;
    // The first free slot, or NET_SLOT_NONE.
    uint32_t    Head;
    // The number of free slots.
    uint32_t    Count;
    // Records, RecordSize and LinkOffset locate the link field of a record.
    uint8_t*    Records;
    size_t      RecordSize;
    size_t      LinkOffset;
} NetSlotFreeList_t;

/**
 * @brief Sets up an empty free list.
 *
 * @param name       What the records are. The string must stay valid for as
 *                   long as the list is used.
 * @param records    The array of records. It must outlive the list.
 * @param recordSize Size of one record in bytes.
 * @param linkOffset Offset of the uint32_t link field in a record.
 */
__EXTERN void
NetSlotFreeListInit(
    _Out_ NetSlotFreeList_t* list,
    _In_  const char*        name,
    _In_  void*              records,
    _In_  size_t             recordSize,
    _In_  size_t             linkOffset);

// Sets up the free list of an array of records. field is the name of the
// uint32_t link field of a record.
#define NET_SLOT_FREE_LIST_INIT(list, name, records, field) \
    NetSlotFreeListInit((list), (name), (records), sizeof((records)[0]), \
                        (size_t)((uint8_t*)&(records)[0].field - (uint8_t*)&(records)[0]))

/**
 * @brief Puts a slot on the list without changing its generation. This is for
 * the setup of a table, which gives every record its first generation itself.
 * A slot that held a record goes back through NetSlotFreeListRelease, unless
 * the table advances the generation itself because it allows fewer
 * generations than a uint64_t (the output engine, output/output.c).
 *
 * @param slot Slot to add. It must not be on a list.
 */
__EXTERN void
NetSlotFreeListPut(
    _In_ NetSlotFreeList_t* list,
    _In_ uint32_t           slot);

/**
 * @brief Takes a free slot for a new record.
 *
 * @param slotOut Receives the slot. Its link field is set to NET_SLOT_NONE.
 * @return true and the slot, or false if no slot is free. Nothing is written
 *         on failure.
 */
__EXTERN bool
NetSlotFreeListTake(
    _In_  NetSlotFreeList_t* list,
    _Out_ uint32_t*          slotOut);

/**
 * @brief Gives a slot back when its record is removed. The slot gets its next
 * generation, so every reference to the removed record turns stale, and goes
 * back on the list.
 *
 * @param slot       Slot to release. It must not be on a list.
 * @param generation The generation field of the record.
 * @return true if the slot can be taken again. false if it has run out of
 *         generations, which is logged. The slot then stays off the list for
 *         good and the generation is unchanged. The caller marks its record
 *         as retired.
 */
__EXTERN bool
NetSlotFreeListRelease(
    _In_    NetSlotFreeList_t* list,
    _In_    uint32_t           slot,
    _InOut_ uint64_t*          generation);

/**
 * @return true if no slot is free.
 */
static inline bool
NetSlotFreeListIsEmpty(
    _In_ const NetSlotFreeList_t* list)
{
    return list->Head == NET_SLOT_NONE;
}

/**
 * @brief Where one slot of a slot table is in its life.
 */
enum NetSlotState {
    // The slot holds no record and is on the free list.
    NET_SLOT_STATE_FREE = 0,
    // The slot holds a record. A reference with its generation is current.
    NET_SLOT_STATE_USED,
    // The generation was used up. The slot is never handed out again, because
    // a wrapped generation could make an old reference match a new record.
    NET_SLOT_STATE_RETIRED
};

/**
 * @brief What a slot table keeps for one slot.
 */
typedef struct NetSlotStatus {
    enum NetSlotState State;
    uint64_t          Generation;
    // The next slot on the free list, or NET_SLOT_NONE at its end and while
    // the slot is not free.
    uint32_t          NextFree;
} NetSlotStatus_t;

/**
 * @brief One table of records with its slots.
 */
typedef struct NetSlotTable {
    // What the records of the table are, for example "interface". Only used
    // in log messages.
    const char*       Name;
    uint32_t          Capacity;
    // The number of slots that hold a record.
    uint32_t          UsedCount;
    // One entry per slot.
    NetSlotStatus_t*  Status;
    // Capacity records of RecordSize bytes each. The record of a slot is at
    // the same index as its status. The owner of the table usually keeps a
    // typed pointer to the same array.
    void*             Records;
    size_t            RecordSize;
    // The free slots, linked through the NextFree field of their status.
    NetSlotFreeList_t Free;
} NetSlotTable_t;

/**
 * @brief Allocates the slots and the records of a table. Every slot starts
 * free with the first generation, the lowest slot is handed out first, and
 * every record starts zeroed.
 *
 * @param table      Table to set up. It needs no setup before this call.
 * @param name       What the records of the table are. The string must stay
 *                   valid for as long as the table is used.
 * @param capacity   Number of slots. Must be nonzero and below NET_SLOT_NONE.
 * @param recordSize Size of one record in bytes. Must be nonzero.
 * @return OS_EOK, OS_EINVALPARAMS for a bad argument, or OS_EOOM. The table is
 *         unchanged on failure.
 */
__EXTERN oserr_t
NetSlotTableInit(
    _Out_ NetSlotTable_t* table,
    _In_  const char*     name,
    _In_  uint32_t        capacity,
    _In_  size_t          recordSize);

/**
 * @brief Frees the slots and the records of a table. The table can be set up
 * again afterwards. Destroying a table that was zeroed and never set up does
 * nothing.
 */
__EXTERN void
NetSlotTableDestroy(
    _In_ NetSlotTable_t* table);

/**
 * @brief Takes a free slot for a new record. The slot that was released last
 * is taken first.
 *
 * @param slotOut       Receives the slot.
 * @param generationOut Receives the generation of the slot. Together they make
 *                      the reference to the new record.
 * @return OS_EOK, or OS_EBUSY if no slot is free. Nothing is written on failure.
 */
__EXTERN oserr_t
NetSlotTableTake(
    _In_  NetSlotTable_t* table,
    _Out_ uint32_t*       slotOut,
    _Out_ uint64_t*       generationOut);

/**
 * @brief Gives a slot back when its record is removed. The slot gets its next
 * generation, so every reference to the removed record turns stale, and goes
 * back on the free list. A slot that has run out of generations is retired
 * instead, which is logged. The table then holds one record less for good.
 *
 * @param slot Slot to release. It must be in use. A slot that is not is logged
 *             and left as it is.
 */
__EXTERN void
NetSlotTableRelease(
    _In_ NetSlotTable_t* table,
    _In_ uint32_t        slot);

/**
 * @return true if the slot holds a record. A slot outside the table does not.
 */
static inline bool
NetSlotTableIsUsed(
    _In_ const NetSlotTable_t* table,
    _In_ uint32_t              slot)
{
    return slot < table->Capacity && table->Status[slot].State == NET_SLOT_STATE_USED;
}

/**
 * @brief Tells if a reference names the record that a slot holds now.
 *
 * @param slot       Slot of the reference.
 * @param generation Generation of the reference.
 * @return true if the slot is in use and has this generation. false for a
 *         stale reference, a zeroed reference or a slot outside the table.
 */
static inline bool
NetSlotTableIsCurrent(
    _In_ const NetSlotTable_t* table,
    _In_ uint32_t              slot,
    _In_ uint64_t              generation)
{
    return NetSlotIsInRange(slot, generation, table->Capacity) &&
           table->Status[slot].State == NET_SLOT_STATE_USED &&
           table->Status[slot].Generation == generation;
}

/**
 * @return true if NetSlotTableTake would find a slot. A table checks this
 *         before it changes anything for a new record.
 */
static inline bool
NetSlotTableHasFree(
    _In_ const NetSlotTable_t* table)
{
    return !NetSlotFreeListIsEmpty(&table->Free);
}

/**
 * @brief Turns a reference into the record it names.
 *
 * @param slot       Slot of the reference.
 * @param generation Generation of the reference.
 * @return The record, or NULL for a stale reference, a zeroed reference or a
 *         slot outside the table.
 */
static inline void*
NetSlotTableResolve(
    _In_ const NetSlotTable_t* table,
    _In_ uint32_t              slot,
    _In_ uint64_t              generation)
{
    if (!NetSlotTableIsCurrent(table, slot, generation)) {
        return NULL;
    }
    return (uint8_t*)table->Records + (size_t)slot * table->RecordSize;
}

#endif //!__NETD_UTIL_SLOT_H__
