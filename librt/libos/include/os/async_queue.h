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
 *
 * Asynchronous queue
 * - A scheduler of green threads uses one queue as the NotificationHandle of
 *   its asynchronous system calls. A blocking call then returns OS_EFORKED, and
 *   its result appears later in the queue's completion ring. Posting on the
 *   queue handle (OSNotificationQueuePost) wakes threads in OSAsyncQueueWait.
 */

#ifndef __OS_ASYNC_QUEUE_H__
#define __OS_ASYNC_QUEUE_H__

#include <os/osdefs.h>
#include <os/types/async.h>
#include <os/types/handle.h>
#include <os/types/time.h>

/**
 * @brief An asynchronous queue and its completion ring.
 * Handle is the queue handle. Pass it as OSAsyncContext_t::NotificationHandle.
 * Buffer is the SHM_ASYNC buffer that holds the ring, and Ring is its mapping.
 */
typedef struct OSAsyncQueue {
    OSHandle_t               Handle;
    OSHandle_t               Buffer;
    OSAsyncCompletionRing_t* Ring;
} OSAsyncQueue_t;

_CODE_BEGIN

/**
 * @brief Creates an asynchronous queue with a one page completion ring.
 *
 * @param queueOut Receives the queue on success.
 * @return OS_EOK, OS_EINVALPARAMS if queueOut is NULL, or an error from the
 *         buffer or queue creation. Nothing is left allocated on error.
 */
CRTDECL(oserr_t,
OSAsyncQueueCreate(
    _Out_ OSAsyncQueue_t* queueOut));

/**
 * @brief Destroys the queue and unmaps its ring.
 *
 * Results that were not delivered yet are lost. The kernel frees the records
 * of waits that are still pending.
 *
 * @param queue The queue to destroy.
 */
CRTDECL(void,
OSAsyncQueueDestroy(
    _In_ OSAsyncQueue_t* queue));

/**
 * @brief Reads the ring's Sequence. Read it before looking for work, and pass
 * it to OSAsyncQueueWait, so a result or post in between is never missed.
 *
 * @param queue The queue.
 * @return The current Sequence value.
 */
CRTDECL(int,
OSAsyncQueueSequence(
    _In_ OSAsyncQueue_t* queue));

/**
 * @brief Sleeps until the ring's Sequence differs from sequence.
 *
 * @param queue The queue.
 * @param sequence The value last read with OSAsyncQueueSequence.
 * @param deadline Optional absolute deadline, or NULL to wait without one.
 * @return OS_EOK when woken, OS_EINTERRUPTED if Sequence had already changed,
 *         OS_ETIMEOUT, or an error from the handle lookup.
 */
CRTDECL(oserr_t,
OSAsyncQueueWait(
    _In_ OSAsyncQueue_t* queue,
    _In_ int             sequence,
    _In_ OSTimestamp_t*  deadline));

/**
 * @brief Ends a pending asynchronous wait with OS_ETIMEOUT.
 *
 * A wait record has no kernel timer, so the scheduler calls this when the
 * deadline of a pending call passes. The result then arrives through the ring
 * like any other. Call it only while the call is still pending, so the context
 * cannot have started another call yet.
 *
 * @param queue The queue.
 * @param context The OSAsyncContext_t of the pending call.
 * @return OS_EOK if a queued wait was ended. OS_ENOENT if none was queued, because
 *         the wait already finished (its result is in the ring) or because it
 *         runs in a forked kernel thread, which keeps its own deadline.
 */
CRTDECL(oserr_t,
OSAsyncQueueCancel(
    _In_ OSAsyncQueue_t*   queue,
    _In_ OSAsyncContext_t* context));

/**
 * @brief Delivers every new result in the ring to its OSAsyncContext_t.
 *
 * Each result's Status is stored into the ErrorCode of the context it was
 * reported for, with release ordering, the same way a forked kernel thread
 * stores it. Only one thread may deliver for a queue at a time.
 *
 * @param queue The queue.
 * @return The number of results delivered.
 */
CRTDECL(int,
OSAsyncQueueDeliver(
    _In_ OSAsyncQueue_t* queue));

_CODE_END

#endif //!__OS_ASYNC_QUEUE_H__
