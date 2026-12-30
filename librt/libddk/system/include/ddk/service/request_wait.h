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
 * Waits for the answer to a request sent with the program's IPC client
 * (GetGrachtClient), up to a deadline. It checks the request state and sleeps
 * with usched_job_sleep between checks so other jobs keep running and the
 * program's event loop receives the answer. deviced uses this for requests to
 * GPIO and clock controller drivers and for stop requests during system
 * shutdown, and powerd uses it for shutdown steps.
 *
 * The answer must arrive through the program's own event loop, which runs on
 * another job. A service or module started by the runtime in librt/libcrt
 * has such a loop.
 */

#ifndef __DDK_SERVICE_REQUEST_WAIT_H__
#define __DDK_SERVICE_REQUEST_WAIT_H__

#include <ddk/ddkdefs.h>
#include <time.h>

struct gracht_message_context;

_CODE_BEGIN

/**
 * @brief Make the IPC client forget a sent request, so a late answer is
 * dropped. Use it for a request that will not be waited for, for example
 * when the deadline could not be computed. A failure is logged, and leaves
 * only the client's record of the request behind.
 *
 * @param context The request, sent with the program's IPC client.
 * @param request Name of the request, for the log line.
 */
DDKDECL(void,
RequestAbandon(
    _In_ struct gracht_message_context* context,
    _In_ const char*                    request));

/**
 * @brief Wait until the answer to a sent request has arrived, or until a
 * deadline. This job only checks the state of the request, and sleeps
 * between the checks, so the program keeps handling other requests while it
 * waits.
 *
 * A request that fails or runs out of time is abandoned, so the IPC client
 * forgets it and drops a late answer. The caller may then reuse or free the
 * request context.
 *
 * @param context The request, sent with the program's IPC client.
 * @param request Name of the request, for the log lines.
 * @param deadline Absolute TIME_MONOTONIC time (timespec_get) after which the wait gives up.
 * @param pollMs Milliseconds between two checks. 0 counts as 1.
 * @return OS_EOK when the answer can be read with the request's _result
 *         function, OS_ETIMEOUT when no answer arrived before the deadline,
 *         OS_ECONNABORTED when the transport reports the request as failed,
 *         or OS_EUNKNOWN when the clock could not be read or the job could
 *         not sleep.
 */
DDKDECL(oserr_t,
RequestWait(
    _In_ struct gracht_message_context* context,
    _In_ const char*                    request,
    _In_ const struct timespec*         deadline,
    _In_ uint32_t                       pollMs));

_CODE_END
#endif //!__DDK_SERVICE_REQUEST_WAIT_H__
