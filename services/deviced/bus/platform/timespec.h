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
 * Arithmetic on the time points that the platform bus waits for. The bus
 * sleeps with usched_job_sleep, which takes a UTC time point, so deadlines
 * are kept as struct timespec values read with timespec_get(TIME_UTC).
 */

#ifndef __DEVICED_PLATFORM_TIMESPEC_H__
#define __DEVICED_PLATFORM_TIMESPEC_H__

#include <os/osdefs.h>
#include <time.h>

// Unit conversions for time points and the distances added to them.
#define PLATFORM_NSEC_PER_SEC  1000000000L
#define PLATFORM_NSEC_PER_USEC 1000L
#define PLATFORM_USEC_PER_SEC  1000000U
#define PLATFORM_USEC_PER_MSEC 1000U

/**
 * @brief Check whether one time point lies before another.
 *
 * @param first Time point to check.
 * @param second Time point to compare with.
 * @return Nonzero when first is earlier than second.
 */
static inline int
PlatformTimeBefore(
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
PlatformTimeAddUs(
    _InOut_ struct timespec* time,
    _In_    uint32_t         microseconds)
{
    time->tv_sec += microseconds / PLATFORM_USEC_PER_SEC;
    time->tv_nsec += (long)(microseconds % PLATFORM_USEC_PER_SEC) * PLATFORM_NSEC_PER_USEC;
    if (time->tv_nsec >= PLATFORM_NSEC_PER_SEC) {
        time->tv_sec++;
        time->tv_nsec -= PLATFORM_NSEC_PER_SEC;
    }
}

#endif //!__DEVICED_PLATFORM_TIMESPEC_H__
