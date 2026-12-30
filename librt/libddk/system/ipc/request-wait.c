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
 * The wait for the answer to a request, with a deadline. See
 * ddk/request-wait.h.
 */

#include <ddk/service/request_wait.h>
#include <os/syslog.h>
#include <gracht/client.h>
#include <internal/_utils.h>
#include <os/usched/job.h>

#define __NSEC_PER_SEC  1000000000L
#define __NSEC_PER_MSEC 1000000L

// Nonzero when first is earlier than second.
static int
__TimeBefore(
    _In_ const struct timespec* first,
    _In_ const struct timespec* second)
{
    if (first->tv_sec != second->tv_sec) {
        return first->tv_sec < second->tv_sec;
    }
    return first->tv_nsec < second->tv_nsec;
}

// Moves a time point with tv_nsec below one second forward.
static void
__TimeAddMs(
    _InOut_ struct timespec* time,
    _In_    uint32_t         milliseconds)
{
    time->tv_sec += milliseconds / 1000U;
    time->tv_nsec += (long)(milliseconds % 1000U) * __NSEC_PER_MSEC;
    if (time->tv_nsec >= __NSEC_PER_SEC) {
        time->tv_sec++;
        time->tv_nsec -= __NSEC_PER_SEC;
    }
}

void
RequestAbandon(
    _In_ struct gracht_message_context* context,
    _In_ const char*                    request)
{
    // A failure here leaves the request tracked by the client. Its late answer
    // is then kept until the client is shut down, which costs memory only.
    if (gracht_client_abandon(GetGrachtClient(), context) != 0) {
        WARNING("RequestAbandon: %s could not be forgotten by the IPC client", request);
    }
}

oserr_t
RequestWait(
    _In_ struct gracht_message_context* context,
    _In_ const char*                    request,
    _In_ const struct timespec*         deadline,
    _In_ uint32_t                       pollMs)
{
    struct timespec now;
    struct timespec wake;
    int             status;

    if (pollMs == 0) {
        pollMs = 1;
    }

    // The event loop receives the answer on another job. This job only
    // checks the request state, so it never takes the answer from that loop.
    for (;;) {
        status = gracht_client_get_status(GetGrachtClient(), context);
        if (status == GRACHT_MESSAGE_COMPLETED) {
            return OS_EOK;
        }

        if (status != GRACHT_MESSAGE_INPROGRESS) {
            // Inspecting a failed request does not consume it. Forget it, so
            // the client does not keep its record.
            WARNING("RequestWait: %s failed in the transport (%i)", request, status);
            RequestAbandon(context, request);
            return OS_ECONNABORTED;
        }

        // usched_job_sleep takes a time on the monotonic clock, and so does
        // the deadline.
        if (timespec_get(&now, TIME_MONOTONIC) != TIME_MONOTONIC) {
            ERROR("RequestWait: %s could not read the clock", request);
            RequestAbandon(context, request);
            return OS_EUNKNOWN;
        }

        if (!__TimeBefore(&now, deadline)) {
            // Forget the request so a late answer is dropped instead of being
            // matched against memory that no longer belongs to it.
            WARNING("RequestWait: %s got no answer before its deadline", request);
            RequestAbandon(context, request);
            return OS_ETIMEOUT;
        }

        wake = now;
        __TimeAddMs(&wake, pollMs);
        if (__TimeBefore(deadline, &wake)) {
            wake = *deadline;
        }

        if (usched_job_sleep(&wake) != 0) {
            ERROR("RequestWait: %s could not sleep until the next check", request);
            RequestAbandon(context, request);
            return OS_EUNKNOWN;
        }
    }
}
