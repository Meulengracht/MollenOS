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
 * Boot-time start of IOMMU units, shared by every architecture. One futex
 * word holds the start state, and every waiter shares one deadline that
 * counts monotonic system time.
 */

#include <component/timer.h>
#include <debug.h>
#include <futex.h>
#include <limits.h>

#include "iommu-start.h"

// Progress of the boot-time unit start, kept in g_startState.
// NOTHING:  no unit start was begun. This is the value at boot, so a build
//           without units never waits.
// RUNNING:  DMAIOMMUStartBegin was called, and DMAIOMMUStartFinish was not.
// FINISHED: DMAIOMMUStartFinish was called.
enum __IOMMUStartState {
    __IOMMU_START_NOTHING = 0,
    __IOMMU_START_RUNNING,
    __IOMMU_START_FINISHED
};

// The futex word that waiters sleep on. It holds an enum __IOMMUStartState.
static _Atomic(int) g_startState = __IOMMU_START_NOTHING;

// Monotonic system time in nanoseconds when unit start began. It is written
// once, before g_startState becomes RUNNING, and only read by callers that saw
// RUNNING, so it needs no lock.
static uint64_t g_startTimestamp;

oserr_t
DMAIOMMUStartBegin(void)
{
    UInteger64_t frequency;
    tick_t       now;
    int          state;

    // The deadline counts monotonic system time. A clock that does not run yet
    // would make every wait last forever.
    SystemTimerGetClockFrequency(&frequency);
    if (frequency.QuadPart == 0) {
        ERROR("DMAIOMMUStartBegin: unit start requires a running system clock");
        return OS_ENOTSUPPORTED;
    }

    state = atomic_load(&g_startState);
    if (state != __IOMMU_START_NOTHING) {
        ERROR("DMAIOMMUStartBegin: unit start has already begun (state %i)", state);
        return OS_EBUSY;
    }

    // Write the start time before the state says RUNNING. A waiter that reads
    // RUNNING then also reads this start time.
    SystemTimerGetTimestamp(&now);
    g_startTimestamp = (uint64_t)now;
    atomic_store(&g_startState, __IOMMU_START_RUNNING);
    return OS_EOK;
}

oserr_t
DMAIOMMUStartFinish(void)
{
    int     expected = __IOMMU_START_RUNNING;
    oserr_t status;

    if (!atomic_compare_exchange_strong(&g_startState, &expected, __IOMMU_START_FINISHED)) {
        ERROR("DMAIOMMUStartFinish: unit start is not running (state %i)", expected);
        return OS_EBUSY;
    }

    // The state is changed before the wake. FutexWait compares the state under
    // the futex lock before it sleeps, so a waiter either sees FINISHED or is
    // already queued and gets woken here. OS_ENOENT means nobody was waiting.
    // Flags 0 selects a shared futex, found by physical address, because the
    // waiters run in other memory spaces than the start thread.
    status = FutexWake(&g_startState, INT_MAX, 0);
    if (status != OS_EOK && status != OS_ENOENT) {
        ERROR("DMAIOMMUStartFinish: waking the waiters failed: %u", status);
        return status;
    }
    return OS_EOK;
}

oserr_t
DMAIOMMUStartWait(void)
{
    OSTimestamp_t deadline;
    tick_t        now;
    uint64_t      elapsed;
    oserr_t       status;

    for (;;) {
        if (atomic_load(&g_startState) != __IOMMU_START_RUNNING) {
            return OS_EOK;
        }

        // Unsigned subtraction stays correct across a counter wraparound, as
        // long as the elapsed time is smaller than the counter range.
        SystemTimerGetTimestamp(&now);
        elapsed = (uint64_t)now - g_startTimestamp;
        if (elapsed >= DMA_IOMMU_START_TIMEOUT_NS) {
            return OS_ETIMEOUT;
        }

        // FutexWait takes a wall-clock deadline. The wall clock jumps forward
        // when the boot-time clock sync finishes, so a fresh deadline is built
        // from the monotonic time that is left on every pass. A jump during a
        // sleep then only ends that sleep early, and the next pass sleeps for
        // the rest.
        SystemTimerGetWallClockTime(&deadline);
        OSTimestampAddNsec(&deadline, &deadline, (int64_t)(DMA_IOMMU_START_TIMEOUT_NS - elapsed));

        // Flags 0 selects the shared futex that DMAIOMMUStartFinish wakes.
        status = FutexWait(
            NULL,
            &g_startState,
            __IOMMU_START_RUNNING,
            0,
            NULL,
            0,
            0,
            &deadline
        );

        // OS_EOK: woken. OS_EINTERRUPTED: the state changed before this thread
        // could sleep. OS_ETIMEOUT: the wall-clock deadline passed. Each of these
        // goes back to reading the state and the monotonic time.
        if (status != OS_EOK && status != OS_EINTERRUPTED && status != OS_ETIMEOUT) {
            ERROR("DMAIOMMUStartWait: waiting for unit start failed: %u", status);
            return status;
        }
    }
}
