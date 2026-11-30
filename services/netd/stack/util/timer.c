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
 * Timer queue implemented as a binary min-heap of preallocated records.
 * The heap orders timers by deadline, then by scheduling order. Every record
 * knows its heap position, so update and cancel are bounded by the heap height.
 */

#include "timer.h"
#include "slot.h"
#include <ddk/utils.h>
#include <stdlib.h>
#include <string.h>

typedef struct __TimerRecord {
    uint64_t        Deadline;
    // Scheduling order. It breaks ties between timers with the same deadline.
    uint64_t        Sequence;
    NetTimerEvent_t Event;
    // Position in the heap, or NET_SLOT_NONE while the record is not pending.
    uint32_t        HeapIndex;
} __TimerRecord_t;

struct NetTimerQueue {
    // Which slots hold a pending timer, and the generation of each slot. A
    // slot is in use from NetTimerSchedule until the timer expires or is
    // cancelled, so a reference to an earlier timer of the slot is stale.
    NetSlotTable_t   Slots;
    // One record per slot. The array belongs to Slots.
    __TimerRecord_t* Records;
    // Heap of record slots, with Count entries.
    uint32_t*        Heap;
    uint32_t         Count;
    uint64_t         NextSequence;
};

oserr_t
NetTimerQueueCreate(
    _In_  uint32_t          capacity,
    _Out_ NetTimerQueue_t** queueOut)
{
    NetTimerQueue_t* queue;
    uint32_t         i;
    oserr_t          oserr;

    if (capacity == 0 || capacity >= NET_SLOT_NONE || queueOut == NULL) {
        return OS_EINVALPARAMS;
    }

    queue = calloc(1, sizeof(NetTimerQueue_t));
    if (queue == NULL) {
        ERROR("NET-TIMER: failed to allocate the timer queue");
        return OS_EOOM;
    }

    // The slot table logs why it could not be set up.
    oserr = NetSlotTableInit(&queue->Slots, "timer", capacity, sizeof(__TimerRecord_t));
    if (oserr != OS_EOK) {
        free(queue);
        return oserr;
    }
    queue->Records = queue->Slots.Records;

    queue->Heap = calloc(capacity, sizeof(uint32_t));
    if (queue->Heap == NULL) {
        ERROR("NET-TIMER: failed to allocate a heap of %u timers", capacity);
        NetSlotTableDestroy(&queue->Slots);
        free(queue);
        return OS_EOOM;
    }

    for (i = 0; i < capacity; i++) {
        queue->Records[i].HeapIndex = NET_SLOT_NONE;
    }
    *queueOut = queue;
    return OS_EOK;
}

void
NetTimerQueueDestroy(
    _In_ NetTimerQueue_t* queue)
{
    if (queue == NULL) {
        return;
    }
    free(queue->Heap);
    NetSlotTableDestroy(&queue->Slots);
    free(queue);
}

// Orders two heap entries: earlier deadline first, then earlier scheduling.
static bool
__Before(
    _In_ const NetTimerQueue_t* queue,
    _In_ uint32_t               slotA,
    _In_ uint32_t               slotB)
{
    const __TimerRecord_t* a = &queue->Records[slotA];
    const __TimerRecord_t* b = &queue->Records[slotB];

    if (a->Deadline != b->Deadline) {
        return a->Deadline < b->Deadline;
    }
    return a->Sequence < b->Sequence;
}

// Puts a record at a heap index and keeps its stored position in step.
static void
__Place(
    _In_ NetTimerQueue_t* queue,
    _In_ uint32_t         index,
    _In_ uint32_t         slot)
{
    queue->Heap[index] = slot;
    queue->Records[slot].HeapIndex = index;
}

// Moves the entry at a heap index towards the root until its parent is due
// before it.
static void
__SiftUp(
    _In_ NetTimerQueue_t* queue,
    _In_ uint32_t         index)
{
    uint32_t slot = queue->Heap[index];

    while (index > 0) {
        uint32_t parent = (index - 1) / 2;
        if (!__Before(queue, slot, queue->Heap[parent])) {
            break;
        }
        __Place(queue, index, queue->Heap[parent]);
        index = parent;
    }
    __Place(queue, index, slot);
}

// Moves the entry at a heap index away from the root until both of its
// children are due after it.
static void
__SiftDown(
    _In_ NetTimerQueue_t* queue,
    _In_ uint32_t         index)
{
    uint32_t slot = queue->Heap[index];

    for (;;) {
        uint32_t child = index * 2 + 1;
        if (child >= queue->Count) {
            break;
        }
        if (child + 1 < queue->Count && __Before(queue, queue->Heap[child + 1], queue->Heap[child])) {
            child++;
        }
        if (!__Before(queue, queue->Heap[child], slot)) {
            break;
        }
        __Place(queue, index, queue->Heap[child]);
        index = child;
    }
    __Place(queue, index, slot);
}

// Resolves a reference to its pending record. A reference to a timer that has
// expired or was cancelled resolves to NULL.
static __TimerRecord_t*
__Resolve(
    _In_ NetTimerQueue_t*     queue,
    _In_ const NetTimerRef_t* ref)
{
    if (queue == NULL || ref == NULL ||
        !NetSlotTableIsCurrent(&queue->Slots, ref->Slot, ref->Generation)) {
        return NULL;
    }
    return &queue->Records[ref->Slot];
}

// Takes the record at a heap index out of the heap and gives its slot back.
static void
__RemoveAt(
    _In_ NetTimerQueue_t* queue,
    _In_ uint32_t         index)
{
    uint32_t         slot = queue->Heap[index];
    __TimerRecord_t* record = &queue->Records[slot];
    uint32_t         moved;

    queue->Count--;
    if (index != queue->Count) {
        // Fill the hole with the last entry, then restore the heap order in
        // whichever direction that entry needs to move.
        moved = queue->Heap[queue->Count];
        __Place(queue, index, moved);
        __SiftUp(queue, index);
        __SiftDown(queue, queue->Records[moved].HeapIndex);
    }

    record->HeapIndex = NET_SLOT_NONE;
    NetSlotTableRelease(&queue->Slots, slot);
}

oserr_t
NetTimerSchedule(
    _In_  NetTimerQueue_t*       queue,
    _In_  uint64_t               deadline,
    _In_  const NetTimerEvent_t* event,
    _Out_ NetTimerRef_t*         refOut)
{
    __TimerRecord_t* record;
    NetTimerRef_t    ref;
    oserr_t          oserr;

    if (queue == NULL || event == NULL || refOut == NULL || deadline == NET_TIME_NONE) {
        return OS_EINVALPARAMS;
    }
    if (!NetSlotTableHasFree(&queue->Slots)) {
        return OS_EBUSY;
    }
    if (queue->NextSequence == UINT64_MAX) {
        return OS_EOVERFLOW;
    }

    oserr = NetSlotTableTake(&queue->Slots, &ref.Slot, &ref.Generation);
    if (oserr != OS_EOK) {
        ERROR("NET-TIMER: taking a free timer slot failed: %u", oserr);
        return oserr;
    }

    record = &queue->Records[ref.Slot];
    record->Deadline = deadline;
    record->Sequence = queue->NextSequence++;
    record->Event = *event;
    __Place(queue, queue->Count, ref.Slot);
    queue->Count++;
    __SiftUp(queue, record->HeapIndex);

    *refOut = ref;
    return OS_EOK;
}

oserr_t
NetTimerUpdate(
    _In_ NetTimerQueue_t*     queue,
    _In_ const NetTimerRef_t* ref,
    _In_ uint64_t             deadline)
{
    __TimerRecord_t* record = __Resolve(queue, ref);

    if (deadline == NET_TIME_NONE) {
        return OS_EINVALPARAMS;
    }
    if (record == NULL) {
        return OS_ENOENT;
    }
    if (queue->NextSequence == UINT64_MAX) {
        return OS_EOVERFLOW;
    }

    record->Deadline = deadline;
    record->Sequence = queue->NextSequence++;
    __SiftUp(queue, record->HeapIndex);
    __SiftDown(queue, record->HeapIndex);
    return OS_EOK;
}

oserr_t
NetTimerCancel(
    _In_ NetTimerQueue_t*     queue,
    _In_ const NetTimerRef_t* ref)
{
    __TimerRecord_t* record = __Resolve(queue, ref);
    if (record == NULL) {
        return OS_ENOENT;
    }
    __RemoveAt(queue, record->HeapIndex);
    return OS_EOK;
}

oserr_t
NetTimerPopExpired(
    _In_  NetTimerQueue_t* queue,
    _In_  uint64_t         now,
    _Out_ NetTimerEvent_t* eventOut)
{
    __TimerRecord_t* record;

    if (queue->Count == 0) {
        return OS_ENOENT;
    }
    record = &queue->Records[queue->Heap[0]];
    if (record->Deadline > now) {
        return OS_ENOENT;
    }

    *eventOut = record->Event;
    __RemoveAt(queue, 0);
    return OS_EOK;
}

uint64_t
NetTimerGetNextDeadline(
    _In_ NetTimerQueue_t* queue)
{
    if (queue->Count == 0) {
        return NET_TIME_NONE;
    }
    return queue->Records[queue->Heap[0]].Deadline;
}

uint32_t
NetTimerGetCount(
    _In_ NetTimerQueue_t* queue)
{
    return queue->Count;
}
