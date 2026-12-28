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
 * - Lets a userspace scheduler wait for many blocking system calls without a
 *   kernel thread per call. A system call that would block links an AsyncWait_t
 *   record into a futex queue and returns OS_EFORKED. When the futex is woken,
 *   the record's result is written into the queue's completion ring, which is
 *   shared memory (SHM_ASYNC) that the scheduler reads. The scheduler sleeps
 *   on the ring's Sequence field with AsyncQueueWait.
 * - A record has no kernel timer. When a wait has a deadline, the scheduler
 *   keeps its own timer and ends the wait with AsyncQueueCancel, which reports
 *   OS_ETIMEOUT through the ring like any other result.
 *
 * Locking:
 * A record is linked into a futex queue under that futex's lock. The futex lock
 * is always taken before the queue lock, never the other way around. Completing
 * a record must never call FutexWake for a futex that can hold records, so the
 * Sequence field is woken with FutexWakeThreads.
 */

#ifndef __VALI_ASYNC_QUEUE_H__
#define __VALI_ASYNC_QUEUE_H__

#include <os/osdefs.h>
#include <os/types/async.h>
#include <os/types/time.h>
#include <ds/list.h>

/**
 * Largest number of entries in a completion ring. This is also the largest
 * number of records a queue keeps, so it bounds the queue's kernel allocation.
 * Must be a power of two (see AsyncQueueCreate).
 */
#define ASYNC_QUEUE_MAX_CAPACITY 256

/**
 * The element key that marks a futex queue entry as an AsyncWait_t. The entry of
 * a blocked thread is struct __FutexWaiter (see futex.c), whose key is 0.
 */
#define ASYNC_WAIT_ELEMENT_KEY ((void*)(uintptr_t)1)

struct AsyncQueue;

enum AsyncWaitState {
    AsyncWaitState_FREE,     // The record is unused.
    AsyncWaitState_RESERVED, // Taken by FutexWaitAsync, not yet in a futex queue.
    AsyncWaitState_QUEUED    // Linked into the futex queue named by FutexItem.
};

/**
 * @brief One asynchronous wait. Records belong to their queue and are reused.
 * Header is the futex queue entry, with key ASYNC_WAIT_ELEMENT_KEY and value
 * pointing back to the record. FutexItem is the futex the record is linked
 * into. It is set by the futex code under that futex's lock, and futex items
 * are never freed. It is atomic because a cancel reads it before it can take
 * that lock. Cookie is the userspace OSAsyncContext_t address that the result
 * is reported for. State holds an enum AsyncWaitState.
 */
typedef struct AsyncWait {
    element_t          Header;
    struct AsyncQueue* Queue;
    _Atomic(void*)     FutexItem;
    uint64_t           Cookie;
    _Atomic(int)       State;
    struct AsyncWait*  NextFree;
} AsyncWait_t;

/**
 * @brief Creates an asynchronous queue that writes into an SHM_ASYNC buffer.
 *
 * The buffer must be accessible to the caller. The queue keeps its own
 * reference to the buffer until the queue is destroyed. The ring header in the
 * buffer is reset. The ring holds the largest power of two of entries that
 * fits after the header, up to ASYNC_QUEUE_MAX_CAPACITY.
 *
 * @param shmHandle The SHM_ASYNC buffer.
 * @param handleOut Receives the queue handle on success.
 * @return OS_EOK, OS_EINVALPARAMS for a missing output, a buffer of another
 *         kind or a buffer too small for one entry, OS_EOOM, or an error from
 *         the buffer lookup.
 */
KERNELAPI oserr_t KERNELABI
AsyncQueueCreate(
    _In_  uuid_t  shmHandle,
    _Out_ uuid_t* handleOut);

/**
 * @brief Sleeps until the ring's Sequence differs from expectedSequence.
 *
 * Returns at once if Sequence has already changed. Every completion and every
 * MarkHandle on the queue handle advances Sequence.
 *
 * @param handle Queue handle accessible to the caller.
 * @param expectedSequence The Sequence value the caller last read from the ring.
 * @param deadline Optional absolute deadline, or NULL to wait without one.
 * @return OS_EOK when woken, OS_EINTERRUPTED if Sequence had already changed,
 *         OS_ETIMEOUT, or an error from the handle lookup.
 */
KERNELAPI oserr_t KERNELABI
AsyncQueueWait(
    _In_ uuid_t         handle,
    _In_ int            expectedSequence,
    _In_ OSTimestamp_t* deadline);

/**
 * @brief Ends a queued wait with OS_ETIMEOUT, when its deadline has passed.
 *
 * The scheduler calls this from its own timer. The record is completed the same
 * way as by a wake, so OS_ETIMEOUT reaches userspace through the ring. A wait
 * that a wake already finished, or that runs in a forked thread (which keeps
 * its own deadline), has no queued record, and nothing changes.
 *
 * @param handle Queue handle accessible to the caller.
 * @param cookie Userspace address of the OSAsyncContext_t of the wait.
 * @return OS_EOK if a queued record was ended, OS_ENOENT if none was queued for
 *         the cookie, or an error from the handle lookup.
 */
KERNELAPI oserr_t KERNELABI
AsyncQueueCancel(
    _In_ uuid_t   handle,
    _In_ uint64_t cookie);

/**
 * @brief Advances the ring's Sequence and wakes every thread in AsyncQueueWait.
 *
 * MarkHandle calls this for queue handles, so a post on the queue handle wakes
 * the scheduler. Safe from interrupt handlers and with the handle set lock held.
 *
 * @param handle Queue handle. Any kernel reference is accepted.
 * @return OS_EOK, or an error from the handle lookup.
 */
KERNELAPI oserr_t KERNELABI
AsyncQueueSignal(
    _In_ uuid_t handle);

/**
 * @brief Reserves a record for an asynchronous wait.
 *
 * A record can only be reserved while the ring has room for its result, so a
 * completion never overwrites an entry the scheduler has not read. On success
 * the caller holds a reference to the queue. It must end the reservation with
 * either AsyncQueueReservationLinked or AsyncQueueReservationCancel.
 *
 * @param handle Queue handle accessible to the caller.
 * @param cookie Userspace address of the OSAsyncContext_t for the wait.
 * @param waitOut Receives the reserved record on success.
 * @return OS_EOK, OS_EBUSY if the ring has no room, or an error from the handle
 *         lookup (OS_ENOENT or a type error if the handle is not a queue).
 */
KERNELAPI oserr_t KERNELABI
AsyncQueueReserve(
    _In_  uuid_t        handle,
    _In_  uint64_t      cookie,
    _Out_ AsyncWait_t** waitOut);

/**
 * @brief Marks a reserved record as linked into a futex queue.
 *
 * Call with the futex lock held, right after linking the record. The queue
 * reference from AsyncQueueReserve is not released here, because the record
 * may complete as soon as the futex lock is dropped. Release it afterwards
 * with ReleaseGlobalHandle on the handle value returned here.
 *
 * @param wait A record in AsyncWaitState_RESERVED.
 * @return The queue handle to release after the futex lock is dropped.
 */
KERNELAPI uuid_t KERNELABI
AsyncQueueReservationLinked(
    _In_ AsyncWait_t* wait);

/**
 * @brief Frees a reserved record that was never linked, and releases the queue
 * reference taken by AsyncQueueReserve.
 *
 * @param wait A record in AsyncWaitState_RESERVED. Not used after this call.
 */
KERNELAPI void KERNELABI
AsyncQueueReservationCancel(
    _In_ AsyncWait_t* wait);

/**
 * @brief Writes the result of a woken record into the completion ring.
 *
 * Call with the futex lock held, after the record has been removed from the
 * futex queue. The record is free again when this returns. The queue stays
 * allocated until the caller passes the returned queue to AsyncQueueWakeWaiters,
 * which it must do after dropping the futex lock.
 *
 * @param wait A record in AsyncWaitState_QUEUED that was just unlinked.
 * @param status The result reported to userspace.
 * @return The queue to pass to AsyncQueueWakeWaiters.
 */
KERNELAPI struct AsyncQueue* KERNELABI
AsyncQueueComplete(
    _In_ AsyncWait_t* wait,
    _In_ oserr_t      status);

/**
 * @brief Wakes the threads sleeping in AsyncQueueWait after a completion, and
 * ends the use of the queue that AsyncQueueComplete started.
 *
 * Call without any futex lock held.
 *
 * @param queue The queue returned by AsyncQueueComplete.
 */
KERNELAPI void KERNELABI
AsyncQueueWakeWaiters(
    _In_ struct AsyncQueue* queue);

/**
 * @brief Frees a record that was removed from its futex queue without a result.
 *
 * Only the queue destructor uses this, through FutexCancelAsyncWait. Call with
 * the futex lock held, after the record has been unlinked.
 *
 * @param wait A record in AsyncWaitState_QUEUED that was just unlinked.
 */
KERNELAPI void KERNELABI
AsyncQueueForget(
    _In_ AsyncWait_t* wait);

#endif //!__VALI_ASYNC_QUEUE_H__
