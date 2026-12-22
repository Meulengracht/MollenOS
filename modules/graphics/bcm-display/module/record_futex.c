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
 * bcm-display module: the futex calls on the Changes word of a progress
 * record (R8 of docs/display-render-wait-design.md). The graphics service
 * wakes the word after a change that ends a job or changes the state of its
 * session. The render wait job (render_wait.c) waits on it. The module wakes
 * it itself before it releases a record and when it unloads, so the job
 * looks again.
 *
 * Both calls use a shared futex, without FUTEX_FLAG_PRIVATE. The kernel finds
 * a shared futex by the physical address of its page (__GetFutexKey in
 * kernel/sync/futex.c), so the module's read-only mapping of the record and
 * the graphics service's own mapping reach the same futex. A wait only loads
 * the word and a wake does not touch it, so neither needs write access.
 */

#include <limits.h>
#include <os/futex.h>

#include "record_futex.h"

oserr_t
BcmDisplayRecordWait(
    _In_ const GraphicsProgressRecord_t* record,
    _In_ uint32_t                        seen,
    _In_ uint64_t                        deadline,
    _In_ OSAsyncContext_t*               async)
{
    OSFutexParameters_t parameters = { 0 };
    OSTimestamp_t       until;

    // The kernel keeps a pointer to the deadline while the wait runs, and
    // OSFutex returns only after the wait ended, so a local is enough.
    until.Seconds = (int64_t)(deadline / NSEC_PER_SEC);
    until.Nanoseconds = (int64_t)(deadline % NSEC_PER_SEC);

    // The futex word is an int to the kernel. The cast drops const as well:
    // the kernel only loads it.
    parameters.Futex0 = (_Atomic(int)*)&record->Changes;
    parameters.Expected0 = (int)seen;
    parameters.Flags = FUTEX_FLAG_WAIT;
    parameters.Deadline = &until;

    // A usched job starts each asynchronous call with a fresh context.
    if (async != NULL) {
        OSAsyncContextInitialize(async);
    }
    return OSFutex(&parameters, async);
}

oserr_t
BcmDisplayRecordWake(
    _In_ const GraphicsProgressRecord_t* record)
{
    OSFutexParameters_t parameters = { 0 };

    // For a wake, Expected0 is the most waiters to wake.
    parameters.Futex0 = (_Atomic(int)*)&record->Changes;
    parameters.Expected0 = INT_MAX;
    parameters.Flags = FUTEX_FLAG_WAKE;
    return OSFutex(&parameters, NULL);
}
