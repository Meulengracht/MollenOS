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
 * Each round of the loop runs one pass of the stack. The pass also reads the
 * messages of the drivers (adapters.c). After the pass the round sends the requests
 * of all ports to their drivers, so the frames of one pass leave together.
 *
 * The worker sleeps on one event set. It holds a reset event and the Gracht
 * client of each port, so a driver message ends the sleep too. The reset event
 * stays set until the worker reads it, so a wake-up sent just before the worker
 * starts to wait is not lost. Several wake-ups before one read count as one.
 * Callers wake the worker every time they add work and never skip it because the
 * worker seems awake. That keeps the wait simple: there is no case where a
 * skipped wake-up could leave work behind. docs/threading.md lists who wakes the
 * worker.
 */

#include "runtime-private.h"
#include "latency.h"
#include "../adapters/registry/registry.h"
#include <ddk/utils.h>
#include <io.h>
#include <ioset.h>
#include <time.h>

// A signal that fails to reach the worker is found by this bounded wait. It is
// a recovery interval only and is never used to time protocol work.
#define __RECOVERY_WAIT_NANOSECONDS 100000000ULL

// The most events one wait can report: the wake event, and the client of each
// port.
#define __WAIT_EVENTS (NET_ADAPTER_LIMIT + 1)

_Static_assert(NET_ADAPTER_DEADLINE_NONE == NET_TIME_NONE,
               "the registry and the stack must use the same value for no deadline");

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

// Gives the time at which the stack or a port has work without an event,
// whichever comes first.
static uint64_t
__EarlierDeadline(
    _In_ NetworkRuntime_t* runtime)
{
    uint64_t stack = NetCoreGetNextDeadline(runtime->Core);
    uint64_t ports = NetworkAdapterRegistryNextDeadline();

    return ports < stack ? ports : stack;
}

// Waits until the deadline, a wake-up, a driver message or the recovery
// interval, whichever comes first. The wake event is read when it was signaled,
// which resets it. The messages are left for the next pass.
//
// A deadline that has passed does not sleep. The events that are there are
// still collected. A wake event that stays set would only cost another round.
static void
__Wait(
    _In_ NetworkRuntime_t* runtime,
    _In_ uint64_t          now,
    _In_ uint64_t          deadline)
{
    struct ioset_event events[__WAIT_EVENTS];
    struct timespec    until;
    struct timespec*   untilPointer = &until;
    uint64_t           untilNanoseconds;
    int                count;
    int                i;

    // ioset_wait takes the end of the wait as a time on the monotonic clock,
    // not as a duration. now is a reading of that clock
    // (NetworkRuntimeReadClock), so the end is counted from it and the clock
    // is not read again here.
    untilNanoseconds = now + __RECOVERY_WAIT_NANOSECONDS;
    if (deadline <= now) {
        // One nanosecond has always passed, also without a clock.
        untilNanoseconds = 1;
    } else if (now == 0) {
        // The clock could never be read. The worker waits without an end:
        // wake-ups and messages still end the wait, and it never spins.
        WARNING_ONCE(netd_runtime_clock, "NET-RUNTIME: the monotonic clock cannot be read, idle waits have no end");
        untilPointer = NULL;
    } else if (deadline < untilNanoseconds) {
        untilNanoseconds = deadline;
    }
    until.tv_sec = (time_t)(untilNanoseconds / NSEC_PER_SEC);
    until.tv_nsec = (long)(untilNanoseconds % NSEC_PER_SEC);

    // A wait that reaches its end reports no events.
    count = ioset_wait(runtime->EventSet, events, __WAIT_EVENTS, untilPointer);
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

// Reports the latency of the worker when it got worse. latency.h says what
// counts as worse, and limits the reports to one per second. The numbers belong
// together: a long lock wait in one work item is what delays the timers and the
// other interfaces behind it. The report is written between two passes, so the
// time it takes is not part of any measured pass.
static void
__ReportLatency(
    _In_    NetworkRuntime_t*       runtime,
    _In_    uint64_t                now,
    _InOut_ NetworkLatencySample_t* last)
{
    NetworkAdapterRegistryLockStats_t lock;
    NetCoreStats_t                    stats;
    NetworkLatencySample_t            current;
    uint64_t                          budget = NET_SCHEDULER_DEFAULT_MAX_PASS_NANOSECONDS;
    bool                              worse;

    if (!NetworkLatencyCheckIsDue(last, now)) {
        return;
    }
    NetCoreGetStats(runtime->Core, &stats);
    NetworkAdapterRegistryGetLockStats(&lock);

    current.Time = now;
    current.PassMax = stats.PassMaxNanoseconds;
    current.LockWaitMax = lock.WaitMaxNanoseconds;
    current.TimerLateMax = stats.TimerLateMaxNanoseconds;
    current.PassOverruns = stats.PassOverruns;
    worse = NetworkLatencyIsWorse(last, &current, budget);
    *last = current;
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
    NetworkRuntime_t*      runtime = context;
    uint64_t               lastReport = 0;
    uint64_t               lastCount = 0;
    NetworkLatencySample_t latency = { 0 };
    bool                   busy;
    oserr_t                oserr;
    uint64_t               now;

    (void)cancellationToken;
    TRACE("NET-RUNTIME: stack worker starting");
    for (;;) {
        // Only a finished shutdown changes this to OS_EOK, which ends the loop.
        oserr = OS_EBUSY;
        busy = false;
        if (atomic_load(&runtime->State) == NETWORK_RUNTIME_STOPPING) {
            // Shutdown is resumable. The worker keeps calling it while it waits
            // for results and returned buffers, and only leaves when the stack is
            // idle. Nothing is freed because time has passed. The passes of the
            // shutdown read the messages of the drivers as well.
            oserr = NetCoreShutdown(runtime->Core);
        } else {
            busy = NetCoreRunPass(runtime->Core);
        }

        // The clock is read once here, for the end of the pass, the reports and
        // the wait. The pass takes time, so a reading from before it would be out
        // of date.
        now = NetworkRuntimeReadClock(runtime);

        // The requests to the drivers go out after everything the pass did,
        // including the acknowledgments that TCP sends at its end. The last round
        // of a shutdown sends them too.
        NetworkAdapterRegistryEndPass(now);
        if (oserr == OS_EOK) {
            break;
        }

        __ReportWakeFailures(runtime, now, &lastReport, &lastCount);
        __ReportLatency(runtime, now, &latency);
        if (!busy) {
            __Wait(runtime, now, __EarlierDeadline(runtime));
        }
    }
    atomic_store(&runtime->State, NETWORK_RUNTIME_DRAINED);
    TRACE("NET-RUNTIME: stack worker finished");
}
