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
 * C11 timed waits. C11 gives their deadline as a TIME_UTC time, while every
 * wait in usched and the kernel takes a TIME_MONOTONIC time. The deadline is
 * converted once, when the call starts.
 */

#include <stdint.h>
#include <threads.h>
#include <time.h>

// Converts a TIME_UTC deadline into the TIME_MONOTONIC time that is the same
// distance from now. A deadline that has passed becomes the current monotonic
// time, so the wait times out at once. A deadline too far away to add becomes
// the largest time a timespec holds. Returns 0, or -1 with errno set by
// timespec_get when a clock cannot be read.
static int
__UtcToMonotonic(
    _In_  const struct timespec* utcDeadline,
    _Out_ struct timespec*       monotonicDeadline)
{
    struct timespec utcNow;
    struct timespec monotonicNow;
    time_t          seconds;
    time_t          carry;
    long            nanoseconds;

    // timespec_get sets errno when it fails.
    if (timespec_get(&monotonicNow, TIME_MONOTONIC) != TIME_MONOTONIC) {
        return -1;
    }

    if (timespec_get(&utcNow, TIME_UTC) != TIME_UTC) {
        return -1;
    }

    // Distance from now to the deadline, with tv_nsec kept in [0, 1 s).
    // A deadline before the epoch of the UTC clock is also in the past.
    if (utcDeadline->tv_sec < utcNow.tv_sec ||
        (utcDeadline->tv_sec == utcNow.tv_sec && utcDeadline->tv_nsec <= utcNow.tv_nsec)) {
        *monotonicDeadline = monotonicNow;
        return 0;
    }

    seconds = utcDeadline->tv_sec - utcNow.tv_sec;
    nanoseconds = utcDeadline->tv_nsec - utcNow.tv_nsec;
    if (nanoseconds < 0) {
        seconds--;
        nanoseconds += 1000000000L;
    }

    // Add the distance to the monotonic time without overflowing tv_sec. The
    // carry of the nanoseconds is checked together with the seconds.
    nanoseconds += monotonicNow.tv_nsec;
    carry = 0;
    
    if (nanoseconds >= 1000000000L) {
        carry = 1;
        nanoseconds -= 1000000000L;
    }

    if (seconds > (time_t)INT64_MAX - monotonicNow.tv_sec - carry) {
        monotonicDeadline->tv_sec = (time_t)INT64_MAX;
        monotonicDeadline->tv_nsec = 0;
        return 0;
    }

    monotonicDeadline->tv_sec = monotonicNow.tv_sec + seconds + carry;
    monotonicDeadline->tv_nsec = nanoseconds;
    return 0;
}

int
mtx_timedlock(
    _In_ mtx_t* restrict                 mutex,
    _In_ const struct timespec* restrict time_point)
{
    struct timespec deadline;

    if (time_point == NULL) {
        return __to_thrd_error(
            usched_mtx_timedlock(mutex, NULL)
        );
    }

    if (__UtcToMonotonic(time_point, &deadline) != 0) {
        return thrd_error;
    }

    return __to_thrd_error(
        usched_mtx_timedlock(mutex, &deadline)
    );
}

int
cnd_timedwait(
    _In_ cnd_t* restrict                 cond,
    _In_ mtx_t* restrict                 mutex,
    _In_ const struct timespec* restrict time_point)
{
    struct timespec deadline;

    if (time_point == NULL) {
        return __to_thrd_error(
            usched_cnd_timedwait(cond, mutex, NULL)
        );
    }

    if (__UtcToMonotonic(time_point, &deadline) != 0) {
        return thrd_error;
    }

    return __to_thrd_error(
        usched_cnd_timedwait(cond, mutex, &deadline)
    );
}
