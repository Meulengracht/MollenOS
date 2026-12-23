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
 * The rule that decides when the worker reports its latency. See latency.h.
 */

#include "latency.h"
#include "../stack/base/util/nettime.h"

// Tells if a longest time grew and is above the budget.
static bool
__IsNewWorstCase(
    _In_ uint64_t last,
    _In_ uint64_t current,
    _In_ uint64_t budget)
{
    return current > budget && current > last;
}

// Tells if a power of two lies above last and not above current. A number needs
// one more binary digit each time it reaches a power of two, so this is the
// case when current has more binary digits than last.
static bool
__ReachedPowerOfTwo(
    _In_ uint64_t last,
    _In_ uint64_t current)
{
    while (last != 0) {
        last >>= 1;
        current >>= 1;
    }
    return current != 0;
}

bool
NetworkLatencyCheckIsDue(
    _In_ const NetworkLatencySample_t* last,
    _In_ uint64_t                      now)
{
    return now - last->Time >= NET_NANOSECONDS_PER_SECOND;
}

bool
NetworkLatencyIsWorse(
    _In_ const NetworkLatencySample_t* last,
    _In_ const NetworkLatencySample_t* current,
    _In_ uint64_t                      budget)
{
    return __IsNewWorstCase(last->PassMax, current->PassMax, budget) ||
           __IsNewWorstCase(last->LockWaitMax, current->LockWaitMax, budget) ||
           __IsNewWorstCase(last->TimerLateMax, current->TimerLateMax, budget) ||
           __ReachedPowerOfTwo(last->PassOverruns, current->PassOverruns);
}
