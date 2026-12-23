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
 * Work scheduler. See scheduler.h for the rules of a pass.
 */

#include "scheduler.h"
#include <ddk/utils.h>
#include <string.h>

oserr_t
NetSchedulerInit(
    _Out_ NetScheduler_t*             scheduler,
    _In_  const NetSchedulerConfig_t* config)
{
    uint32_t i;

    if (scheduler == NULL || config == NULL || config->Now == NULL ||
        config->MaxItems == 0 || config->MaxPassNanoseconds == 0) {
        return OS_EINVALPARAMS;
    }
    if (config->SourceCount > NET_SCHEDULER_MAX_SOURCES) {
        ERROR("NET-SCHEDULER: %u work sources are more than the %u a scheduler can hold",
              config->SourceCount, NET_SCHEDULER_MAX_SOURCES);
        return OS_EINVALPARAMS;
    }

    for (i = 0; i < config->SourceCount; i++) {
        const NetSchedulerSource_t* source = &config->Sources[i];
        if ((source->HasWork == NULL) != (source->RunOne == NULL)) {
            ERROR("NET-SCHEDULER: work source %u needs both callbacks or none", i);
            return OS_EINVALPARAMS;
        }
        if (source->HasWork != NULL && source->Quota == 0) {
            ERROR("NET-SCHEDULER: work source %u has no quota", i);
            return OS_EINVALPARAMS;
        }
        if (source->DeadlineEndsPass && source->NextDeadline == NULL) {
            ERROR("NET-SCHEDULER: work source %u ends the pass at its deadline but reports none", i);
            return OS_EINVALPARAMS;
        }
    }

    scheduler->Config = *config;
    return OS_EOK;
}

static uint64_t
__Now(
    _In_ const NetScheduler_t* scheduler)
{
    return scheduler->Config.Now(scheduler->Config.ClockContext);
}

// Runs one item of a source if it has one ready. now is the time of the round.
// Returns true if an item ran.
static bool
__RunSource(
    _In_    NetScheduler_t*           scheduler,
    _In_    uint32_t                  index,
    _In_    uint64_t                  now,
    _InOut_ NetSchedulerPassResult_t* result)
{
    const NetSchedulerSource_t* source = &scheduler->Config.Sources[index];

    if (source->HasWork == NULL) {
        return false;
    }
    if (!source->HasWork(source->Context, now)) {
        return false;
    }
    source->RunOne(source->Context, now);
    result->Items[index]++;
    result->TotalItems++;
    return true;
}

// Tells if a source has work at time now.
static bool
__HasWork(
    _In_ const NetScheduler_t* scheduler,
    _In_ uint32_t              index,
    _In_ uint64_t              now)
{
    const NetSchedulerSource_t* source = &scheduler->Config.Sources[index];
    return source->HasWork != NULL && source->HasWork(source->Context, now);
}

void
NetSchedulerRunPass(
    _In_  NetScheduler_t*           scheduler,
    _Out_ NetSchedulerPassResult_t* resultOut)
{
    const NetSchedulerConfig_t* config = &scheduler->Config;
    uint64_t                    now;
    uint64_t                    end;
    uint64_t                    deadline;
    uint32_t                    round;
    bool                        progress;
    uint32_t                    i;

    memset(resultOut, 0, sizeof(NetSchedulerPassResult_t));

    // The pass ends at its time budget, or earlier if a source that asked for
    // it (a timer) comes due before that, so its work is not held back by a
    // long pass.
    now = __Now(scheduler);
    end = config->MaxPassNanoseconds < NET_TIME_NONE - now ? now + config->MaxPassNanoseconds
                                                           : NET_TIME_NONE - 1;
    for (i = 0; i < config->SourceCount; i++) {
        if (!config->Sources[i].DeadlineEndsPass) {
            continue;
        }
        deadline = config->Sources[i].NextDeadline(config->Sources[i].Context);
        if (deadline != NET_TIME_NONE && deadline > now && deadline < end) {
            end = deadline;
        }
    }

    // Work is done in rounds of at most one item per source, always in the
    // order of the list, so the sources that come first in the list come first
    // in every round. Round zero ignores the budget. That reserves one item for
    // every ready source, which guarantees progress for each of them in every
    // pass, and it bounds the work that is not covered by the budget to one
    // item per source. Later rounds only continue while the item limit and the
    // time budget allow it, and each source stops at its quota.
    //
    // Reading the clock is a system call, so it is read once per round and all
    // sources of the round get that time. The time budget is checked only
    // before a round starts. A round that has started runs to its end, so a pass
    // can go over its time budget by at most one round.
    for (round = 0, progress = true; progress && resultOut->TotalItems < config->MaxItems; round++) {
        if (round > 0) {
            now = __Now(scheduler);
            if (now >= end) {
                break;
            }
        }

        progress = false;
        for (i = 0; i < config->SourceCount; i++) {
            if (resultOut->Items[i] >= config->Sources[i].Quota) {
                continue;
            }
            if (round > 0 && resultOut->TotalItems >= config->MaxItems) {
                break;
            }
            if (__RunSource(scheduler, i, now, resultOut)) {
                progress = true;
            }
        }
    }

    // This uses the last time read, so a source that came due after it is not
    // counted. The caller finds that one through NetSchedulerGetNextDeadline.
    for (i = 0; i < config->SourceCount && !resultOut->MoreWork; i++) {
        resultOut->MoreWork = __HasWork(scheduler, i, now);
    }
}

uint64_t
NetSchedulerGetNextDeadline(
    _In_ const NetScheduler_t* scheduler)
{
    uint64_t earliest = NET_TIME_NONE;
    uint32_t i;

    for (i = 0; i < scheduler->Config.SourceCount; i++) {
        const NetSchedulerSource_t* source = &scheduler->Config.Sources[i];
        if (source->NextDeadline != NULL) {
            uint64_t deadline = source->NextDeadline(source->Context);
            if (deadline < earliest) {
                earliest = deadline;
            }
        }
    }
    return earliest;
}
