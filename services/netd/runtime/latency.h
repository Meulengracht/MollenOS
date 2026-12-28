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
 * The rule that decides when the worker reports its latency (worker.c). It is
 * kept apart from the worker loop, reads no clock and logs nothing, so the host
 * tests can build it alone.
 */

#ifndef __NETD_RUNTIME_LATENCY_H__
#define __NETD_RUNTIME_LATENCY_H__

#include <os/osdefs.h>
#include <stdbool.h>
#include <stdint.h>

/**
 * @brief The latency numbers of the worker at one point in time. The numbers
 * count from the start of the runtime, so none of them ever gets smaller.
 */
typedef struct NetworkLatencySample {
    // When the numbers were read, in monotonic nanoseconds.
    uint64_t Time;
    // The longest pass, the longest end of a pass and the latest timer, in
    // nanoseconds. The end of a pass is the time the worker spends on the adapter
    // ports after it (NetworkAdapterRegistryEndPass). It is not part of the pass.
    uint64_t PassMax;
    uint64_t EndPassMax;
    uint64_t TimerLateMax;
    // The number of passes that ran over their budget.
    uint64_t PassOverruns;
} NetworkLatencySample_t;

/**
 * @brief Tells if it is time to look at the latency numbers again. That is at
 * most once per second, which also limits the reports to one per second.
 *
 * @param last The sample of the last check. All zero before the first check.
 * @param now The current time in monotonic nanoseconds.
 */
__EXTERN bool
NetworkLatencyCheckIsDue(
    _In_ const NetworkLatencySample_t* last,
    _In_ uint64_t                      now);

/**
 * @brief Tells if the numbers got worse in a way that is worth a report. One of
 * these is enough:
 *
 *   - The longest pass, the longest end of a pass or the latest timer is a new
 *     worst case and is above the budget.
 *   - The number of overruns reached a power of two (1, 2, 4, 8, ...) since the
 *     last check. A worker that keeps running over its budget is reported ever
 *     more rarely this way, but never goes silent.
 *
 * @param last The sample of the last check. All zero before the first check.
 * @param current The sample to judge, which is newer than last.
 * @param budget The time budget of one pass in nanoseconds.
 */
__EXTERN bool
NetworkLatencyIsWorse(
    _In_ const NetworkLatencySample_t* last,
    _In_ const NetworkLatencySample_t* current,
    _In_ uint64_t                      budget);

#endif //!__NETD_RUNTIME_LATENCY_H__
