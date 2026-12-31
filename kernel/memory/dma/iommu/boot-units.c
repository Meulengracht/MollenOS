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
 * IOMMU Boot Unit List
 * Keeps one record per IOMMU unit that discovery added, starts the units in
 * the iommu thread, and then invokes the registered fault-polling callback
 * on that same thread. Progress of the start is kept in the shared start
 * state of start.c. The power system call turns the units off through the list.
 */

#include <component/timer.h>
#include <debug.h>
#include <dma/iommu/boot-units.h>
#include <futex.h>
#include <scheduler.h>
#include <stdatomic.h>
#include <threading.h>

#include "start.h"

// g_faultPendingMask holds one bit per boot unit index.
_Static_assert(DMA_IOMMU_MAX_UNITS <= 32U,
               "g_faultPendingMask requires DMA_IOMMU_MAX_UNITS <= 32");

// One unit in the list. Ops and Unit are written once by DMAIOMMUBootUnitsAdd
// and do not change after that. State is atomic, because a route lookup may
// read it on any thread while the start thread changes it.
typedef struct __BootUnit {
    const DMAIOMMUBootUnitOps_t*        Ops;
    void*                               Unit;
    _Atomic(enum DMAIOMMUBootUnitState) State;
} __BootUnit_t;

// The records are added on the boot core during discovery, before any other
// thread exists. After that only the iommu thread writes their State.
// g_bootUnitCount does not change once discovery is done, so it needs no lock.
static __BootUnit_t        g_bootUnits[DMA_IOMMU_MAX_UNITS];
static uint32_t            g_bootUnitCount;
static DMAIOMMUFaultPollFn g_faultPoll;
static _Atomic(uint32_t)   g_faultPendingMask;
static _Atomic(int)        g_faultSignal;
static _Atomic(uint32_t)   g_faultWakeErrors;

oserr_t
DMAIOMMUBootUnitsAdd(
    _In_  const DMAIOMMUBootUnitOps_t* ops,
    _In_  void*                        unit,
    _Out_ uint32_t*                    indexOut)
{
    __BootUnit_t* record;

    if (ops == NULL || ops->Start == NULL || ops->Poll == NULL || ops->GetBackend == NULL ||
        unit == NULL || indexOut == NULL) {
        ERROR("DMAIOMMUBootUnitsAdd: missing unit, output or unit call");
        return OS_EINVALPARAMS;
    }

    if (g_bootUnitCount == DMA_IOMMU_MAX_UNITS) {
        ERROR("DMAIOMMUBootUnitsAdd: the list already holds %u units", DMA_IOMMU_MAX_UNITS);
        return OS_ENOTSUPPORTED;
    }

    record = &g_bootUnits[g_bootUnitCount];
    record->Ops = ops;
    record->Unit = unit;
    atomic_store(&record->State, DMAIOMMUBootUnitWaiting);
    *indexOut = g_bootUnitCount++;
    return OS_EOK;
}

// Tells whether at least one unit in the list is in state.
static bool
__AnyUnitIn(
    _In_ enum DMAIOMMUBootUnitState state)
{
    for (uint32_t i = 0; i < g_bootUnitCount; i++) {
        if (atomic_load(&g_bootUnits[i].State) == state) {
            return true;
        }
    }
    return false;
}

// Starts every waiting unit through its Start call and records the result.
// A unit that fails to start keeps its partial hardware state until
// shutdown, and the devices behind it get no DMA. Each log line names the
// unit by its index. The architecture logged which hardware unit that is
// when it added the unit.
static void
__StartWaitingUnits(void)
{
    for (uint32_t i = 0; i < g_bootUnitCount; i++) {
        __BootUnit_t* record = &g_bootUnits[i];
        oserr_t       startStatus;

        if (atomic_load(&record->State) != DMAIOMMUBootUnitWaiting) {
            continue;
        }

        startStatus = record->Ops->Start(record->Unit);
        if (startStatus != OS_EOK) {
            atomic_store(&record->State, DMAIOMMUBootUnitStartFailed);
            ERROR("__StartWaitingUnits: starting IOMMU unit %u failed, devices behind it get no DMA: %u",
                  i, startStatus);
            continue;
        }

        atomic_store(&record->State, DMAIOMMUBootUnitStarted);
        DEBUG("__StartWaitingUnits: IOMMU unit %u started", i);
    }
}

enum __WorkerWaitMode {
    __WorkerWaitPolled = 0,
    __WorkerWaitMixed,
    __WorkerWaitInterrupts
};

// Returns whether started units use interrupts, polling, or a mix of both.
static enum __WorkerWaitMode
__GetWorkerWaitMode(void)
{
    uint32_t started = 0;
    uint32_t interruptUnits = 0;

    for (uint32_t i = 0; i < g_bootUnitCount; i++) {
        const __BootUnit_t* record = &g_bootUnits[i];

        if (atomic_load(&record->State) != DMAIOMMUBootUnitStarted) {
            continue;
        }
        started++;
        if (record->Ops->UsesInterrupts != NULL && record->Ops->UsesInterrupts(record->Unit)) {
            interruptUnits++;
        }
    }
    
    if (started != 0 && interruptUnits == started) {
        return __WorkerWaitInterrupts;
    }
    if (interruptUnits != 0) {
        return __WorkerWaitMixed;
    }
    return __WorkerWaitPolled;
}

// Entry of the iommu thread. Finish is called after every unit record
// is written, so a caller that sees the finished state in DMAIOMMUStartWait
// also sees which units started. When at least one unit started and a fault
// callback is registered, this thread stays alive and handles faults. When all
// started units use interrupts it blocks until woken; in mixed mode it waits
// on a futex with a deadline; in pure-polled mode it sleeps one poll period.
static void
__RunWorker(
    _In_ void* argument)
{
    OSTimestamp_t        deadline;
    enum __WorkerWaitMode waitMode;
    oserr_t              status;

    _CRT_UNUSED(argument);

    __StartWaitingUnits();
    status = DMAIOMMUStartFinish();
    if (status != OS_EOK) {
        ERROR("__RunWorker: recording that unit start finished failed: %u", status);
    }

    if (!__AnyUnitIn(DMAIOMMUBootUnitStarted)) {
        TRACE("__RunWorker: no IOMMU unit started, the fault worker is not needed");
        return;
    }

    if (g_faultPoll == NULL) {
        TRACE("__RunWorker: no fault callback registered, the fault worker is not needed");
        return;
    }

    waitMode = __GetWorkerWaitMode();
    if (waitMode == __WorkerWaitInterrupts) {
        DEBUG("__RunWorker: the IOMMU fault worker waits for fault interrupts from the started units");
        // Drain any fault that arrived between unit start and entering the wait.
        atomic_exchange_explicit(&g_faultPendingMask, 0, memory_order_acq_rel);
        g_faultPoll();
    } else {
        DEBUG("__RunWorker: the IOMMU fault worker polls the started units");
    }

    for (;;) {
        int observed = atomic_load_explicit(&g_faultSignal, memory_order_acquire);

        if (waitMode != __WorkerWaitPolled &&
            atomic_exchange_explicit(&g_faultPendingMask, 0, memory_order_acq_rel) != 0) {
            g_faultPoll();
            continue;
        }

        if (waitMode == __WorkerWaitInterrupts) {
            // FutexWait with flags=0 hashes the shared kernel physical address,
            // matching the ISR FutexWake call regardless of active address space.
            status = FutexWait(NULL, &g_faultSignal, observed, 0, NULL, 0, 0, NULL);
            if (status != OS_EOK && status != OS_EINTERRUPTED) {
                ERROR("__RunWorker: waiting for fault interrupts failed: %u", status);
                SystemTimerGetMonotonicTime(&deadline);
                OSTimestampAddNsec(&deadline, &deadline, DMA_IOMMU_FAULT_POLL_PERIOD_NS);
                status = SchedulerSleep(&deadline);
                if (status != OS_EOK && status != OS_EINTERRUPTED) {
                    ERROR("__RunWorker: sleeping after wait failure failed: %u", status);
                }
            }
        } else if (waitMode == __WorkerWaitMixed) {
            SystemTimerGetMonotonicTime(&deadline);
            OSTimestampAddNsec(&deadline, &deadline, DMA_IOMMU_FAULT_POLL_PERIOD_NS);

            status = FutexWait(NULL, &g_faultSignal, observed, 0, NULL, 0, 0, &deadline);
            if (status != OS_EOK && status != OS_ETIMEOUT && status != OS_EINTERRUPTED) {
                ERROR("__RunWorker: waiting between polling rounds failed: %u", status);
                status = SchedulerSleep(&deadline);
                if (status != OS_EOK && status != OS_EINTERRUPTED) {
                    ERROR("__RunWorker: sleeping between two rounds failed: %u", status);
                }
            }
        } else {
            // SchedulerSleep takes a deadline on the monotonic clock, which a
            // change of the wall clock does not move.
            SystemTimerGetMonotonicTime(&deadline);
            OSTimestampAddNsec(&deadline, &deadline, DMA_IOMMU_FAULT_POLL_PERIOD_NS);

            status = SchedulerSleep(&deadline);
            if (status != OS_EOK && status != OS_EINTERRUPTED) {
                ERROR("__RunWorker: sleeping between two rounds failed: %u", status);
            }
        }

        if (waitMode != __WorkerWaitPolled) {
            atomic_exchange_explicit(&g_faultPendingMask, 0, memory_order_acq_rel);
        }
        g_faultPoll();
    }
}

void
DMAIOMMUBootUnitsNotifyFault(
    _In_ uint32_t index)
{
    oserr_t status;

    if (index >= DMA_IOMMU_MAX_UNITS) {
        return;
    }

    atomic_fetch_or_explicit(&g_faultPendingMask, 1U << index, memory_order_release);
    atomic_fetch_add_explicit(&g_faultSignal, 1, memory_order_release);

    // flags=0 matches FutexWait in __RunWorker so ISR wakes hit the same key.
    status = FutexWake(&g_faultSignal, 1, 0);
    if (status != OS_EOK && status != OS_ENOENT) {
        // Avoid logging inside interrupt context.
        atomic_fetch_add_explicit(&g_faultWakeErrors, 1, memory_order_relaxed);
    }
}

void
DMAIOMMUBootUnitsStartWorker(
    _In_Opt_ DMAIOMMUFaultPollFn pollFaults)
{
    uuid_t  thread;
    oserr_t status;
    oserr_t finishStatus;

    if (!__AnyUnitIn(DMAIOMMUBootUnitWaiting)) {
        TRACE("DMAIOMMUBootUnitsStartWorker: no IOMMU unit waits to be started");
        return;
    }

    // Store the fault callback before beginning start and creating the thread,
    // so __RunWorker observes it once the thread starts running.
    g_faultPoll = pollFaults;

    // The order matters. Begin fixes the shared deadline and marks start as
    // running before the thread exists, so the thread can never finish
    // before start has begun.
    status = DMAIOMMUStartBegin();
    if (status != OS_EOK) {
        ERROR("DMAIOMMUBootUnitsStartWorker: unit start could not begin, no IOMMU unit will be started: %u",
              status);
        return;
    }

    status = ThreadCreate(
        "iommu",
        __RunWorker,
        NULL,
        THREADING_KERNELMODE,
        UUID_INVALID,
        0,
        0,
        &thread
    );
    if (status != OS_EOK) {
        ERROR("DMAIOMMUBootUnitsStartWorker: creating the iommu thread failed, no IOMMU unit will be started: %u",
              status);

        // No thread will finish start, so finish it here. Otherwise every
        // caller of DMAIOMMUStartWait would wait for the whole deadline.
        finishStatus = DMAIOMMUStartFinish();
        if (finishStatus != OS_EOK) {
            ERROR("DMAIOMMUBootUnitsStartWorker: recording that unit start finished failed: %u",
                  finishStatus);
        }
    }
}

// The list does not change after discovery, so the walk needs no lock. The state
// of a unit is not looked at (see <dma/iommu.h>).
void
DMAIOMMUBootUnitsStop(void)
{
    for (uint32_t i = 0; i < g_bootUnitCount; i++) {
        const __BootUnit_t* record = &g_bootUnits[i];
        oserr_t             status;

        if (record->Ops->Stop == NULL) {
            continue;
        }

        status = record->Ops->Stop(record->Unit);
        if (status != OS_EOK) {
            ERROR("DMAIOMMUBootUnitsStop: stopping IOMMU unit %u failed: %u", i, status);
        }
    }
}

oserr_t
DMAIOMMUBootUnitsGetState(
    _In_  uint32_t                    index,
    _Out_ enum DMAIOMMUBootUnitState* stateOut)
{
    if (stateOut == NULL) {
        ERROR("DMAIOMMUBootUnitsGetState: missing state output for unit %u", index);
        return OS_EINVALPARAMS;
    }

    if (index >= g_bootUnitCount) {
        return OS_ENOENT;
    }

    *stateOut = atomic_load(&g_bootUnits[index].State);
    return OS_EOK;
}

oserr_t
DMAIOMMUBootUnitsGetStartedUnit(
    _In_  uint32_t         index,
    _Out_ DMAIOMMUUnit_t** unitOut)
{
    const __BootUnit_t* record;

    if (unitOut == NULL) {
        ERROR("DMAIOMMUBootUnitsGetStartedUnit: missing unit output for unit %u", index);
        return OS_EINVALPARAMS;
    }

    if (index >= g_bootUnitCount) {
        return OS_ENOENT;
    }

    record = &g_bootUnits[index];
    if (atomic_load(&record->State) != DMAIOMMUBootUnitStarted) {
        return OS_ENOENT;
    }

    *unitOut = record->Ops->GetBackend(record->Unit);
    return OS_EOK;
}

oserr_t
DMAIOMMUBootUnitsPoll(
    _In_  uint32_t         index,
    _Out_ DMAIOMMUUnit_t** unitOut,
    _Out_ DMAIOMMUFault_t* faults,
    _In_  uint32_t         capacity,
    _Out_ uint32_t*        countOut)
{
    __BootUnit_t* record;

    if (unitOut == NULL || faults == NULL || capacity == 0 || countOut == NULL) {
        ERROR("DMAIOMMUBootUnitsPoll: invalid output or capacity %u for unit %u", capacity, index);
        return OS_EINVALPARAMS;
    }

    // Only a started unit is polled. A unit that failed to start keeps its
    // partial hardware state, and devices behind it never got DMA, so it has
    // nothing to report to the DMA layer.
    *countOut = 0;
    if (index >= g_bootUnitCount) {
        return OS_ENOENT;
    }

    record = &g_bootUnits[index];
    if (atomic_load(&record->State) != DMAIOMMUBootUnitStarted) {
        return OS_ENOENT;
    }

    // The Poll call takes the unit's lock itself and sets *countOut on every
    // return. Its status is passed on unchanged.
    *unitOut = record->Ops->GetBackend(record->Unit);
    return record->Ops->Poll(record->Unit, faults, capacity, countOut);
}
