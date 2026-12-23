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
 *
 * Bounded work selection for a worker.
 *
 * A worker has several kinds of work, each fed by its own bounded queue. The
 * scheduler decides which kind runs next. It does not know what the work is.
 * Every kind is a source with two callbacks: one that tells if an item is
 * ready, and one that processes exactly one item. The worker lists its sources
 * in the order they run. The list of the stack worker is in
 * core/pass.c.
 *
 * Every pass has a finite budget, so a flood in one source cannot starve the
 * rest. A pass is made of rounds that run at most one item of each ready
 * source, in the order of the list. The first round is exempt from the budget
 * and gives every ready source one item. Further rounds run only while the
 * budget allows. The item limit is checked before every item, so only the first
 * round can go over it, by at most one item per source. The time limit is
 * checked before every further round, and a round that has started runs to its
 * end, so a pass can go over its time limit by at most one round.
 *
 * The clock is read once per round, because a read is a system call. All
 * callbacks of a round get the same time, which can be as old as the round.
 */

#ifndef __NETD_UTIL_SCHEDULER_H__
#define __NETD_UTIL_SCHEDULER_H__

#include "nettime.h"
#include <os/osdefs.h>
#include <stdbool.h>

// The most sources one scheduler can hold.
#define NET_SCHEDULER_MAX_SOURCES 16

// Starting points for tuning, from the IP stack design.
#define NET_SCHEDULER_DEFAULT_MAX_ITEMS            32
#define NET_SCHEDULER_DEFAULT_MAX_PASS_NANOSECONDS 50000

/**
 * @brief One source of work. An unused entry leaves both callbacks NULL.
 */
typedef struct NetSchedulerSource {
    void*    Context;
    // Tells if an item can run at time now, the time at which the round started.
    bool     (*HasWork)(void* context, uint64_t now);
    // Processes one item. Only called after HasWork returned true, with the
    // same time.
    void     (*RunOne)(void* context, uint64_t now);
    // Optional. Gives the time at which the source will have work although it
    // has none now, or NET_TIME_NONE.
    uint64_t (*NextDeadline)(void* context);
    // The largest number of items of this source that one pass may run.
    uint32_t Quota;
    // Makes a pass start no further round once NextDeadline of this source has
    // come due, so its work is not held back by the rest of a long pass. It is
    // meant for timers and needs NextDeadline.
    bool     DeadlineEndsPass;
} NetSchedulerSource_t;

/**
 * @brief The scheduler configuration.
 */
typedef struct NetSchedulerConfig {
    // SourceCount entries, in the order they run within a round.
    NetSchedulerSource_t Sources[NET_SCHEDULER_MAX_SOURCES];
    uint32_t             SourceCount;
    // Supplies monotonic nanoseconds, with ClockContext as its context, so the
    // scheduler itself never calls the operating system.
    void*                ClockContext;
    uint64_t             (*Now)(void* context);
    // MaxItems and MaxPassNanoseconds limit one pass. They stop further
    // rounds, but the first round still gives every ready source one item. The
    // time is only checked between rounds.
    uint32_t             MaxItems;
    uint64_t             MaxPassNanoseconds;
} NetSchedulerConfig_t;

typedef struct NetScheduler {
    NetSchedulerConfig_t Config;
} NetScheduler_t;

/**
 * @brief Report of one pass.
 */
typedef struct NetSchedulerPassResult {
    // The items run per source, at the index the source has in the
    // configuration.
    uint32_t Items[NET_SCHEDULER_MAX_SOURCES];
    uint32_t TotalItems;
    // Set if any source still has work, in which case the caller starts
    // another pass without sleeping.
    bool     MoreWork;
} NetSchedulerPassResult_t;

/**
 * @brief Sets up a scheduler. The scheduler needs no allocation.
 *
 * @param config Sources and limits. Now is required, and so are nonzero
 *        MaxItems and MaxPassNanoseconds. SourceCount is at most
 *        NET_SCHEDULER_MAX_SOURCES. A source needs both callbacks and a nonzero
 *        quota, or none of them, and DeadlineEndsPass needs NextDeadline.
 * @return OS_EOK or OS_EINVALPARAMS.
 */
__EXTERN oserr_t
NetSchedulerInit(
    _Out_ NetScheduler_t*             scheduler,
    _In_  const NetSchedulerConfig_t* config);

/**
 * @brief Runs one pass.
 */
__EXTERN void
NetSchedulerRunPass(
    _In_  NetScheduler_t*           scheduler,
    _Out_ NetSchedulerPassResult_t* resultOut);

/**
 * @return The earliest time at which a source will have work, or NET_TIME_NONE.
 *         The runtime sleeps until then if the last pass reported no more work.
 */
__EXTERN uint64_t
NetSchedulerGetNextDeadline(
    _In_ const NetScheduler_t* scheduler);

#endif //!__NETD_UTIL_SCHEDULER_H__
