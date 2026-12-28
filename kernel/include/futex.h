/**
 * Copyright 2019, Philip Meulengracht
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
 */

#ifndef __FUTEX_H__
#define __FUTEX_H__

#include <os/types/async.h>
#include <os/types/time.h>
#include <os/futex.h>

struct AsyncWait;

KERNELAPI void KERNELABI
FutexInitialize(void);

/* FutexWait
 * Performs an atomic check-and-wait operation on the given atomic variable. It must match
 * the expected value otherwise the wait is ignored.
 *
 * A wake and a deadline can meet. The wait then returns OS_EOK if a wake took the thread
 * off the futex queue, even if the deadline passed or a signal arrived first. That wake is
 * spent on this thread, so the caller must act on it. OS_ETIMEOUT (the deadline passed) and
 * OS_EINTERRUPTED (a signal, a request to end the thread, or a value that did not match)
 * mean that no wake was spent on it. */
KERNELAPI oserr_t KERNELABI
FutexWait(
        _In_ OSAsyncContext_t* asyncContext,
        _In_ _Atomic(int)*     futex,
        _In_ int               expectedValue,
        _In_ int               flags,
        _In_ _Atomic(int)*     futex2,
        _In_ int               count,
        _In_ int               operation,
        _In_ OSTimestamp_t*    deadline);

/**
 * @brief Starts an asynchronous wait without a forked thread.
 *
 * asyncContext->NotificationHandle must be an asynchronous queue (see
 * async_queue.h) with room for one more result. Then a wait record is linked
 * into the futex queue and the call returns OS_EFORKED at once. When a
 * FutexWake reaches the record, OS_EOK is written into the queue's completion
 * ring for asyncContext. The record has no deadline and no wake operation. A
 * caller whose wait has a deadline relies on the scheduler to end the record
 * with AsyncQueueCancel when it passes.
 *
 * @param asyncContext Userspace completion data for the system call.
 * @param futex The futex. Must stay mapped while the record is queued.
 * @param expectedValue The record is only queued while *futex holds this value.
 * @param flags FUTEX_FLAG_PRIVATE or 0.
 * @return OS_EFORKED when the record is queued, OS_EINTERRUPTED if the value
 *         differs, OS_ENOTSUPPORTED if no record can be used (the caller then
 *         falls back to FutexWait), OS_ENOENT if a shared futex is not mapped,
 *         or OS_EOOM.
 */
KERNELAPI oserr_t KERNELABI
FutexWaitAsync(
        _In_ OSAsyncContext_t* asyncContext,
        _In_ _Atomic(int)*     futex,
        _In_ int               expectedValue,
        _In_ int               flags);

/**
 * @brief Removes an asynchronous wait record from its futex queue, if it is
 * still queued, and frees it without a result. Used by the queue destructor.
 *
 * @param wait The record. It may already have been woken and freed.
 */
KERNELAPI void KERNELABI
FutexCancelAsyncWait(
        _In_ struct AsyncWait* wait);

/**
 * @brief Ends a queued asynchronous wait record early with the given result.
 *
 * Used by AsyncQueueCancel when a wait's deadline has passed. The record is
 * only ended if it is still queued for cookie. Then the result goes through
 * the queue's ring like a wake's result.
 *
 * @param wait The record. It may already have been woken and reused.
 * @param cookie Userspace address of the OSAsyncContext_t of the wait.
 * @param status The result to report, normally OS_ETIMEOUT.
 * @return OS_EOK if the record was ended, or OS_ENOENT if it was not queued
 *         for cookie anymore.
 */
KERNELAPI oserr_t KERNELABI
FutexCompleteAsyncWait(
        _In_ struct AsyncWait* wait,
        _In_ uint64_t          cookie,
        _In_ oserr_t           status);

/**
 * @brief Wakes up to count blocked threads, and leaves asynchronous wait
 * records queued. The asynchronous queue uses this for its Sequence field,
 * because completing a record from here could start another wake.
 *
 * @return OS_EOK if a waiting thread was taken off the queue, OS_ENOENT if there
 *         was no waiter, or the first error from the scheduler. An error does not
 *         stop the wake of the other threads.
 */
KERNELAPI oserr_t KERNELABI
FutexWakeThreads(
    _In_ _Atomic(int)* futex,
    _In_ int           count,
    _In_ int           flags);

/* FutexWake
 * Wakes up to Count waiters on the given atomic variable, in the order they came. A thread
 * whose deadline has passed counts as well, as long as it is still in the futex queue. Its
 * wait returns OS_EOK. The return values are those of FutexWakeThreads. */
KERNELAPI oserr_t KERNELABI
FutexWake(
    _In_ _Atomic(int)* Futex,
    _In_ int           Count,
    _In_ int           Flags);

/* FutexWakeOperation
 * Wakes up a blocked thread on the given atomic variable. */
KERNELAPI oserr_t KERNELABI
FutexWakeOperation(
    _In_ _Atomic(int)* Futex,
    _In_ int           Count,
    _In_ _Atomic(int)* Futex2,
    _In_ int           Count2,
    _In_ int           Operation,
    _In_ int           Flags);

#endif //!__FUTEX_H__
