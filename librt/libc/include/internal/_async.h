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
 */

#ifndef __INTERNAL_ASYNC_H__
#define __INTERNAL_ASYNC_H__

#include <os/types/async.h>
#include <os/types/time.h>
#include <time.h>

/**
 * @brief Wait for an asynchronous syscall and return its completion status.
 *
 * Pass the deadline the syscall was given. The kernel may finish the wait with
 * a record that has no timer, and then the scheduler ends it at the deadline
 * with OS_ETIMEOUT.
 *
 * @param status Result returned by the syscall.
 * @param async Syscall context. Must be valid when status is OS_EFORKED.
 * @param deadline Absolute TIME_MONOTONIC deadline of the wait, or NULL for none.
 * @return The completed syscall status, or status if the syscall did not continue
 *         asynchronously.
 */
static inline oserr_t
__SyscallAwaitForkUntil(
    _In_ oserr_t              status,
    _In_ OSAsyncContext_t*    async,
    _In_ const OSTimestamp_t* deadline)
{
    if (status != OS_EFORKED) {
        return status;
    }

    // The result arrives through the cooperative scheduler.
    if (deadline == NULL) {
        usched_wait_async_until(NULL);
    } else {
        usched_wait_async_until(&(struct timespec) {
            .tv_sec = (time_t)deadline->Seconds,
            .tv_nsec = (long)deadline->Nanoseconds
        });
    }
    return __atomic_load_n(&async->ErrorCode, __ATOMIC_ACQUIRE);
}

/**
 * @brief Wait for an asynchronous syscall without a deadline. See
 * __SyscallAwaitForkUntil.
 */
static inline oserr_t
__SyscallAwaitFork(
    _In_ oserr_t           status,
    _In_ OSAsyncContext_t* async)
{
    return __SyscallAwaitForkUntil(status, async, NULL);
}

#endif //!__INTERNAL_ASYNC_H__
