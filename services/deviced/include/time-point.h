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
 * Time points that deviced waits for. A job sleeps with usched_job_sleep,
 * which takes a time on the monotonic clock, so deadlines are kept as struct
 * timespec values read with timespec_get(TIME_MONOTONIC).
 */

#ifndef __DEVICED_TIME_POINT_H__
#define __DEVICED_TIME_POINT_H__

#include <os/osdefs.h>
#include <time.h>

// Unit conversions for time points and the distances added to them.
#define DM_NSEC_PER_SEC  1000000000L
#define DM_NSEC_PER_USEC 1000L
#define DM_USEC_PER_SEC  1000000U
#define DM_USEC_PER_MSEC 1000U

/**
 * @brief Check whether one time point lies before another.
 *
 * @param first Time point to check.
 * @param second Time point to compare with.
 * @return Nonzero when first is earlier than second.
 */
static inline int
DmTimeBefore(
    _In_ const struct timespec* first,
    _In_ const struct timespec* second)
{
    if (first->tv_sec != second->tv_sec) {
        return first->tv_sec < second->tv_sec;
    }
    return first->tv_nsec < second->tv_nsec;
}

/**
 * @brief Move a time point forward.
 *
 * @param time Time point with tv_nsec below one second. Updated in place.
 * @param microseconds Distance to add.
 */
static inline void
DmTimeAddUs(
    _InOut_ struct timespec* time,
    _In_    uint32_t         microseconds)
{
    time->tv_sec += microseconds / DM_USEC_PER_SEC;
    time->tv_nsec += (long)(microseconds % DM_USEC_PER_SEC) * DM_NSEC_PER_USEC;
    if (time->tv_nsec >= DM_NSEC_PER_SEC) {
        time->tv_sec++;
        time->tv_nsec -= DM_NSEC_PER_SEC;
    }
}

/**
 * @brief Read the monotonic clock and move the time point a distance forward. This
 * gives the time point to sleep until, for a sleep of that distance from now.
 * The caller decides what a failed clock read means for it.
 *
 * @param microseconds Distance from now.
 * @param time Receives the time point. Holds the clock value, or is undefined,
 *             when the clock could not be read.
 * @return The result of timespec_get: TIME_MONOTONIC on success, anything else
 *         when the clock could not be read.
 */
static inline int
DmTimeFromNow(
    _In_  uint64_t         microseconds,
    _Out_ struct timespec* time)
{
    int status;

    status = timespec_get(time, TIME_MONOTONIC);
    if (status != TIME_MONOTONIC) {
        return status;
    }

    time->tv_sec += (time_t)(microseconds / DM_USEC_PER_SEC);
    time->tv_nsec += (long)(microseconds % DM_USEC_PER_SEC) * DM_NSEC_PER_USEC;
    if (time->tv_nsec >= DM_NSEC_PER_SEC) {
        time->tv_sec++;
        time->tv_nsec -= DM_NSEC_PER_SEC;
    }
    return status;
}

#endif //!__DEVICED_TIME_POINT_H__
