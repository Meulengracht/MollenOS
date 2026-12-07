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
 * The wait for the answer to a request that deviced sent to a driver, with a
 * deadline. See request-wait.h.
 */

#include <ddk/utils.h>
#include <gracht/client.h>
#include <internal/_utils.h>
#include <os/usched/job.h>

#include <request-wait.h>
#include <time-point.h>

void
DmRequestAbandon(
    _In_ struct gracht_message_context* context,
    _In_ const char*                    request)
{
    // A failure here leaves the request tracked by the client. Its late answer
    // is then kept until the client is shut down, which costs memory only.
    if (gracht_client_abandon(GetGrachtClient(), context) != 0) {
        WARNING("DmRequestAbandon: %s could not be forgotten by the IPC client", request);
    }
}

oserr_t
DmRequestWait(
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

    // The service loop receives the answer on another job. This job only
    // checks the request state, so it never takes the answer from that loop.
    for (;;) {
        status = gracht_client_get_status(GetGrachtClient(), context);
        if (status == GRACHT_MESSAGE_COMPLETED) {
            return OS_EOK;
        }

        if (status != GRACHT_MESSAGE_INPROGRESS) {
            // Inspecting a failed request does not consume it. Forget it, so
            // the client does not keep its record.
            WARNING("DmRequestWait: %s failed in the transport (%i)", request, status);
            DmRequestAbandon(context, request);
            return OS_ECONNABORTED;
        }

        // usched_job_sleep takes a UTC time point, so the deadline uses the
        // same clock.
        if (timespec_get(&now, TIME_UTC) != TIME_UTC) {
            ERROR("DmRequestWait: %s could not read the clock", request);
            DmRequestAbandon(context, request);
            return OS_EUNKNOWN;
        }

        if (!DmTimeBefore(&now, deadline)) {
            // Forget the request so a late answer is dropped instead of being
            // matched against memory that no longer belongs to it.
            WARNING("DmRequestWait: %s got no answer before its deadline", request);
            DmRequestAbandon(context, request);
            return OS_ETIMEOUT;
        }

        wake = now;
        DmTimeAddUs(&wake, pollMs * DM_USEC_PER_MSEC);
        if (DmTimeBefore(deadline, &wake)) {
            wake = *deadline;
        }

        if (usched_job_sleep(&wake) != 0) {
            ERROR("DmRequestWait: %s could not sleep until the next check", request);
            DmRequestAbandon(context, request);
            return OS_EUNKNOWN;
        }
    }
}
