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
 * Bounded queue with many producers and one consumer.
 *
 * Every cell has a sequence number. For the cell at position p, the number is p
 * when the cell is free for the producer that claims position p, and p + 1 once
 * the command in it is complete and the consumer may take it. The consumer then
 * sets it to p + capacity, which frees the cell for the next lap. A producer
 * claims a position with a compare and exchange on SubmitPosition, writes its
 * command, and only then publishes the cell with a release store. The consumer
 * reads the sequence with acquire ordering, so it never sees a half written
 * command. Positions wrap at 2^32, so differences are computed as signed 32-bit
 * values, which is correct as long as the capacity is below 2^30.
 */

#include "command-queue.h"
#include <stdlib.h>
#include <string.h>

#define __MAX_CAPACITY (1u << 30)

oserr_t
NetCommandQueueInit(
    _Out_ NetCommandQueue_t* queue,
    _In_  uint32_t           capacity)
{
    uint32_t i;

    // A single cell cannot work: the sequence that publishes a command at
    // position p (p + 1) would equal the sequence that frees the cell for the
    // producer at position p + 1, so the next producer would overwrite an
    // unread command. Two cells keep the two values apart.
    if (queue == NULL || capacity < 2 || capacity > __MAX_CAPACITY || !IsPowerOfTwo(capacity)) {
        return OS_EINVALPARAMS;
    }

    queue->Cells = calloc(capacity, sizeof(NetCommandCell_t));
    if (queue->Cells == NULL) {
        return OS_EOOM;
    }
    for (i = 0; i < capacity; i++) {
        atomic_init(&queue->Cells[i].Sequence, i);
    }
    queue->Mask = capacity - 1;
    queue->TakePosition = 0;
    atomic_init(&queue->SubmitPosition, 0);
    return OS_EOK;
}

void
NetCommandQueueDestroy(
    _In_ NetCommandQueue_t* queue)
{
    free(queue->Cells);
    queue->Cells = NULL;
}

oserr_t
NetCommandQueueSubmit(
    _In_ NetCommandQueue_t*  queue,
    _In_ const NetCommand_t* command)
{
    NetCommandCell_t* cell;
    uint32_t          position = atomic_load_explicit(&queue->SubmitPosition, memory_order_relaxed);

    for (;;) {
        int32_t difference;

        cell = &queue->Cells[position & queue->Mask];
        difference = (int32_t)(atomic_load_explicit(&cell->Sequence, memory_order_acquire) - position);
        if (difference == 0) {
            // The cell is free for this position. Take it, or retry with the
            // position that another producer took first.
            if (atomic_compare_exchange_weak_explicit(&queue->SubmitPosition, &position, position + 1,
                                                      memory_order_relaxed, memory_order_relaxed)) {
                break;
            }
        } else if (difference < 0) {
            // The consumer has not freed this cell from the previous lap.
            return OS_EBUSY;
        } else {
            position = atomic_load_explicit(&queue->SubmitPosition, memory_order_relaxed);
        }
    }

    cell->Command = *command;
    atomic_store_explicit(&cell->Sequence, position + 1, memory_order_release);
    return OS_EOK;
}

oserr_t
NetCommandQueueTake(
    _In_  NetCommandQueue_t* queue,
    _Out_ NetCommand_t*      commandOut)
{
    NetCommandCell_t* cell = &queue->Cells[queue->TakePosition & queue->Mask];
    uint32_t          sequence = atomic_load_explicit(&cell->Sequence, memory_order_acquire);

    if ((int32_t)(sequence - (queue->TakePosition + 1)) != 0) {
        return OS_ENOENT;
    }

    *commandOut = cell->Command;
    atomic_store_explicit(&cell->Sequence, queue->TakePosition + queue->Mask + 1, memory_order_release);
    queue->TakePosition++;
    return OS_EOK;
}

bool
NetCommandQueueHasPending(
    _In_ NetCommandQueue_t* queue)
{
    NetCommandCell_t* cell = &queue->Cells[queue->TakePosition & queue->Mask];
    uint32_t          sequence = atomic_load_explicit(&cell->Sequence, memory_order_acquire);

    return (int32_t)(sequence - (queue->TakePosition + 1)) == 0;
}
