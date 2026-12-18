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
 * The queue that carries worker commands from other threads to the stack
 * worker. See command.h for the commands themselves.
 *
 * The queue is bounded and preallocated. Any number of threads may submit, and
 * only the worker takes. A full queue refuses the command, so a producer that
 * is faster than the worker gets an error and not unbounded memory use.
 *
 * Only the stack uses this header. Code that submits a command includes
 * core.h and calls NetCoreSubmit. docs/threading.md shows how a command
 * reaches the worker.
 */

#ifndef __NETD_CORE_COMMAND_QUEUE_H__
#define __NETD_CORE_COMMAND_QUEUE_H__

#include "command.h"
#include "../base/util/cacheline.h"
#include <stddef.h>
#include <stdatomic.h>

// A cell holds one command and the sequence number that tells which side may use it.
typedef struct NetCommandCell {
    atomic_uint_least32_t Sequence;
    NetCommand_t          Command;
} NetCommandCell_t;

// The padding keeps the submit and take positions on different cache lines.
// Padding is used instead of an alignment requirement, so the queue can live
// in any ordinary allocation.
typedef struct NetCommandQueue {
    atomic_uint_least32_t SubmitPosition;
    uint8_t               PadSubmit[NET_CACHE_LINE_SIZE - sizeof(uint32_t)];
    uint32_t              TakePosition;
    uint8_t               PadTake[NET_CACHE_LINE_SIZE - sizeof(uint32_t)];
    uint32_t              Mask;
    NetCommandCell_t*     Cells;
} NetCommandQueue_t;

_Static_assert(_Alignof(NetCommandQueue_t) <= _Alignof(max_align_t),
               "a queue must not need more alignment than an ordinary allocation gives");

/**
 * @brief Allocates the cells of a queue.
 *
 * @param capacity Number of commands. Must be a power of two, at least two and at most 2^30.
 * @return OS_EOK, OS_EINVALPARAMS or OS_EOOM.
 */
__EXTERN oserr_t
NetCommandQueueInit(
    _Out_ NetCommandQueue_t* queue,
    _In_  uint32_t           capacity);

__EXTERN void
NetCommandQueueDestroy(
    _In_ NetCommandQueue_t* queue);

/**
 * @brief Adds a command. Any thread may call this.
 *
 * @return OS_EOK, or OS_EBUSY if the queue is full. The queue is unchanged on failure.
 */
__EXTERN oserr_t
NetCommandQueueSubmit(
    _In_ NetCommandQueue_t* queue,
    _In_ const NetCommand_t* command);

/**
 * @brief Removes the oldest command that has been completely submitted. Only the
 * worker may call this.
 *
 * @return OS_EOK, or OS_ENOENT if there is none.
 */
__EXTERN oserr_t
NetCommandQueueTake(
    _In_  NetCommandQueue_t* queue,
    _Out_ NetCommand_t*      commandOut);

/**
 * @return true if a command is ready to be taken. Only the worker may call this.
 */
__EXTERN bool
NetCommandQueueHasPending(
    _In_ NetCommandQueue_t* queue);

#endif //!__NETD_CORE_COMMAND_QUEUE_H__
