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
 * The worker loop of the runtime: the clock, the wait for work and the
 * latency reports.
 *
 * The worker sleeps on a reset event. The event stays set until the worker
 * reads it, so a wake-up sent just before the worker starts to wait is not
 * lost. Several wake-ups before one read count as one. Callers wake the worker
 * every time they add work and never skip it because the worker seems awake.
 * That keeps the wait simple: there is no case where a skipped wake-up could
 * leave work behind. docs/threading.md lists who wakes the worker.
 */

#include "runtime-private.h"
#include "../adapters/registry/registry.h"
#include <ddk/utils.h>
#include <io.h>
#include <ioset.h>
#include <time.h>

// A signal that fails to reach the worker is found by this bounded wait. It is
// a recovery interval only and is never used to time protocol work.
#define __RECOVERY_WAIT_NANOSECONDS 100000000ULL

/**
 * Clock and wake event.
 */

uint64_t
NetworkRuntimeReadClock(
    _In_ void* context)
{
    NetworkRuntime_t* runtime = context;
    struct timespec   now;

    // The clock is monotonic. A reading that cannot be converted is ignored
    // and the last value is reused, so time never runs backwards or wraps.
    if (timespec_get(&now, TIME_MONOTONIC) == TIME_MONOTONIC &&
        now.tv_sec >= 0 && (uint64_t)now.tv_sec < (NET_TIME_NONE - 1) / NSEC_PER_SEC - 1) {
        uint64_t nanoseconds = (uint64_t)now.tv_sec * NSEC_PER_SEC + (uint64_t)now.tv_nsec;
        if (nanoseconds > runtime->LastClock) {
            runtime->LastClock = nanoseconds;
        }
    }
    return runtime->LastClock;
}

oserr_t
NetworkRuntimeWakeWorker(
    _In_ void* context)
{
    NetworkRuntime_t* runtime = context;
    unsigned int      one = 1;

    return write(runtime->Wake, &one, sizeof(one)) == (int)sizeof(one) ? OS_EOK : OS_EUNKNOWN;
}

// Waits until the deadline, a wake-up or the recovery interval, whichever comes
// first. The wake event is read when it was signaled, which resets it.
static void
__Wait(
    _In_ NetworkRuntime_t* runtime,
    _In_ uint64_t          now,
    _In_ uint64_t          deadline)
{
    struct ioset_event events[2];
    struct timespec    until;
    uint64_t           waitNanoseconds = __RECOVERY_WAIT_NANOSECONDS;
    uint64_t           untilNanoseconds;
    int                count;
    int                i;

    if (deadline != NET_TIME_NONE) {
        waitNanoseconds = deadline > now ? deadline - now : 0;
        if (waitNanoseconds > __RECOVERY_WAIT_NANOSECONDS) {
            waitNanoseconds = __RECOVERY_WAIT_NANOSECONDS;
        }
    }
    if (waitNanoseconds == 0) {
        return;
    }

    // ioset_wait takes the end of the wait as a time on the monotonic clock,
    // not as a duration. now is a reading of that clock
    // (NetworkRuntimeReadClock), so the end is counted from it and the clock
    // is not read again here.
    untilNanoseconds = now + waitNanoseconds;
    until.tv_sec = (time_t)(untilNanoseconds / NSEC_PER_SEC);
    until.tv_nsec = (long)(untilNanoseconds % NSEC_PER_SEC);

    count = ioset_wait(runtime->EventSet, events, 2, &until);
    for (i = 0; i < count; i++) {
        if (events[i].data.iod == runtime->Wake) {
            unsigned int value;
            (void)read(runtime->Wake, &value, sizeof(value));
        }
    }
}

/**
 * Reports.
 */

// Reports wake-up failures at most once per second.
static void
__ReportWakeFailures(
    _In_    NetworkRuntime_t* runtime,
    _In_    uint64_t          now,
    _InOut_ uint64_t*         lastReport,
    _InOut_ uint64_t*         lastCount)
{
    NetBridgeStats_t stats;

    if (now - *lastReport < NSEC_PER_SEC) {
        return;
    }
    *lastReport = now;
    NetBridgeGetStats(NetCoreGetBridge(runtime->Core), &stats);
    if (stats.WakeFailures != *lastCount) {
        WARNING("NET-RUNTIME: %llu wake-ups of the stack worker failed so far",
                (unsigned long long)stats.WakeFailures);
        *lastCount = stats.WakeFailures;
    }
}

// What the last latency report saw, so a report only follows new worst cases.
typedef struct __LatencyReport {
    uint64_t Time;
    uint64_t LockWaitMax;
    uint64_t TimerLateMax;
    uint64_t PassOverruns;
} __LatencyReport_t;

// Reports at most once per second when a worker pass ran over its budget, or a
// call waited for the adapter registry lock or a timer ran later than one
// pass budget, and the case is worse than the one reported before. The three
// numbers belong together: a long lock wait in one work item is what delays the
// timers and the other interfaces behind it.
static void
__ReportLatency(
    _In_    NetworkRuntime_t*  runtime,
    _In_    uint64_t           now,
    _InOut_ __LatencyReport_t* last)
{
    NetworkAdapterRegistryLockStats_t lock;
    NetCoreStats_t                    stats;
    uint64_t                          budget = NET_SCHEDULER_DEFAULT_MAX_PASS_NANOSECONDS;
    bool                              worse;

    if (now - last->Time < NSEC_PER_SEC) {
        return;
    }
    last->Time = now;
    NetCoreGetStats(runtime->Core, &stats);
    NetworkAdapterRegistryGetLockStats(&lock);

    worse = (lock.WaitMaxNanoseconds > budget && lock.WaitMaxNanoseconds > last->LockWaitMax) ||
            (stats.TimerLateMaxNanoseconds > budget && stats.TimerLateMaxNanoseconds > last->TimerLateMax) ||
            stats.PassOverruns > last->PassOverruns;
    last->LockWaitMax = lock.WaitMaxNanoseconds;
    last->TimerLateMax = stats.TimerLateMaxNanoseconds;
    last->PassOverruns = stats.PassOverruns;
    if (!worse) {
        return;
    }

    WARNING("NET-RUNTIME: worker latency: %llu of %llu passes over %llu ns (longest %llu ns), "
            "registry lock waited %llu of %llu times (longest %llu ns), "
            "registry worker held it at most %llu ns, timers late at most %llu ns",
            (unsigned long long)stats.PassOverruns, (unsigned long long)stats.Passes,
            (unsigned long long)budget, (unsigned long long)stats.PassMaxNanoseconds,
            (unsigned long long)lock.Contended, (unsigned long long)lock.Taken,
            (unsigned long long)lock.WaitMaxNanoseconds,
            (unsigned long long)lock.WorkerHoldMaxNanoseconds,
            (unsigned long long)stats.TimerLateMaxNanoseconds);
}

/**
 * The loop.
 */

void
NetworkRuntimeWorkerMain(
    _In_ void* context,
    _In_ void* cancellationToken)
{
    NetworkRuntime_t* runtime = context;
    uint64_t          lastReport = 0;
    uint64_t          lastCount = 0;
    __LatencyReport_t latency = { 0 };

    (void)cancellationToken;
    TRACE("NET-RUNTIME: stack worker starting");
    for (;;) {
        uint64_t now = NetworkRuntimeReadClock(runtime);
        bool     busy = false;

        if (atomic_load(&runtime->State) == NETWORK_RUNTIME_STOPPING) {
            // Shutdown is resumable. The worker keeps calling it while it waits
            // for results and returned buffers, and only leaves when the stack is
            // idle. Nothing is freed because time has passed.
            if (NetCoreShutdown(runtime->Core) == OS_EOK) {
                break;
            }
        } else {
            busy = NetCoreRunPass(runtime->Core);
        }

        __ReportWakeFailures(runtime, now, &lastReport, &lastCount);
        __ReportLatency(runtime, now, &latency);
        if (!busy) {
            // The time at the top of the loop is out of date after the pass, so
            // the remaining wait is computed from a fresh reading.
            __Wait(runtime, NetworkRuntimeReadClock(runtime), NetCoreGetNextDeadline(runtime->Core));
        }
    }
    atomic_store(&runtime->State, NETWORK_RUNTIME_DRAINED);
    TRACE("NET-RUNTIME: stack worker finished");
}
