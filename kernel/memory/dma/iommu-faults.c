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
 * IOMMU fault worker, shared by every architecture. The iommu-faults thread
 * polls each started unit through DMAIOMMUBootUnitsPoll, passes device faults on
 * to the DMA manager and blocks the devices behind a unit that has failed.
 */

#include <component/timer.h>
#include <debug.h>
#include <dma/iommu.h>
#include <scheduler.h>
#include <stdatomic.h>
#include <threading.h>

#include "attachment_private.h"
#include "iommu-faults.h"
#include "iommu/boot-units.h"

// Whether the iommu-faults thread was created, kept in g_workerState.
// NONE:    no thread exists. This is the value at boot, and again after a
//          failed ThreadCreate.
// RUNNING: the thread was created and runs until shutdown.
enum __IOMMUFaultWorkerState {
    __IOMMU_FAULT_WORKER_NONE = 0,
    __IOMMU_FAULT_WORKER_RUNNING
};

// What the worker does with one unit index.
// POLLING: the index is polled every round. This is the value at boot. An
//          index without a started unit stays here, because
//          DMAIOMMUBootUnitsPoll answers OS_ENOENT for it without touching
//          any hardware.
// FAILED:  the unit has failed. Its devices were blocked if a DMA manager was
//          live at that time, and it is never polled again.
// STOPPED: DMAIOMMUBootUnitsPoll returned a status the worker does not expect.
//          It was logged once, and the unit is never polled again, so the log
//          cannot fill up every round.
enum __IOMMUFaultUnitState {
    __IOMMU_FAULT_UNIT_POLLING = 0,
    __IOMMU_FAULT_UNIT_FAILED,
    __IOMMU_FAULT_UNIT_STOPPED
};

// Worker state of one unit index. NoRouteCount counts the DMAIOMMUFaultNoRoute
// records of the unit. DroppedCount counts the other records that arrived
// while no live DMA manager existed. Both stop at UINT64_MAX.
typedef struct __IOMMUFaultUnit {
    enum __IOMMUFaultUnitState State;
    uint64_t                   NoRouteCount;
    uint64_t                   DroppedCount;
} __IOMMUFaultUnit_t;

// Holds an enum __IOMMUFaultWorkerState.
static _Atomic(int) g_workerState = __IOMMU_FAULT_WORKER_NONE;

// Only the iommu-faults thread reads and writes these records, one round at a
// time, so they need no lock.
static __IOMMUFaultUnit_t g_faultUnits[DMA_IOMMU_MAX_UNITS];

// Adds one to count, which stops at UINT64_MAX. Returns true when the new
// count is a power of two (1, 2, 4, 8 and so on). Only those records are
// logged, the same rule that DMAManagerReportFault uses for domain faults.
// The count is in every log line, so the number of records that were only
// counted can still be worked out.
static bool
__CountRecord(
    _InOut_ uint64_t* count)
{
    if (*count != UINT64_MAX) {
        (*count)++;
    }
    return (*count & (*count - 1)) == 0;
}

// A NoRoute record comes from a hardware ID that is connected to no address
// space, for example a device that firmware left running (B2). It belongs to
// no domain, so it is only counted and logged here.
static void
__CountNoRoute(
    _In_ uint32_t               index,
    _In_ DMAIOMMUUnit_t*        unit,
    _In_ const DMAIOMMUFault_t* fault)
{
    __IOMMUFaultUnit_t* record = &g_faultUnits[index];

    if (!__CountRecord(&record->NoRouteCount)) {
        return;
    }

    WARNING("__CountNoRoute: IOMMU unit %u (%p) refused hardware ID %u, which is connected to no address space "
            "(code 0x%x, %llu such records so far)",
            index, (void*)unit, fault->HardwareID, fault->Code,
            (unsigned long long)record->NoRouteCount);
}

// Without a live DMA manager the record cannot be reported. Before deviced
// creates its manager no domain exists, and a closed manager takes no
// reports. The record is counted, logged by the power-of-two rule and
// dropped.
static void
__DropRecord(
    _In_ uint32_t               index,
    _In_ DMAIOMMUUnit_t*        unit,
    _In_ const DMAIOMMUFault_t* fault)
{
    __IOMMUFaultUnit_t* record = &g_faultUnits[index];

    if (!__CountRecord(&record->DroppedCount)) {
        return;
    }

    WARNING("__DropRecord: IOMMU unit %u (%p) reported a fault of kind %u for hardware ID %u while no DMA manager "
            "is live, the record is dropped (code 0x%x, %llu dropped so far)",
            index, (void*)unit, (unsigned int)fault->Kind, fault->HardwareID, fault->Code,
            (unsigned long long)record->DroppedCount);
}

// DMAManagerReportFault logs the faults it counts and the records it finds no
// domain for (OS_ENOENT). Every other status is unexpected and logged here.
static void
__ReportRecord(
    _In_ uint32_t               index,
    _In_ DMAIOMMUUnit_t*        unit,
    _In_ DMAManager_t*          manager,
    _In_ const DMAIOMMUFault_t* fault)
{
    oserr_t status;

    status = DMAManagerReportFault(manager, unit, fault);
    if (status != OS_EOK && status != OS_ENOENT) {
        ERROR("__ReportRecord: reporting a fault of kind %u for hardware ID %u on IOMMU unit %u failed: %u",
              (unsigned int)fault->Kind, fault->HardwareID, index, status);
    }
}

// Hands each record of one poll call to the matching path. Runs with no lock
// held, because DMAManagerReportFault takes the manager and group locks.
// manager is NULL when no live DMA manager exists.
static void
__HandleRecords(
    _In_ uint32_t               index,
    _In_ DMAIOMMUUnit_t*        unit,
    _In_ DMAManager_t*          manager,
    _In_ const DMAIOMMUFault_t* faults,
    _In_ uint32_t               count)
{
    for (uint32_t i = 0; i < count; i++) {
        if (faults[i].Kind == DMAIOMMUFaultNoRoute) {
            __CountNoRoute(index, unit, &faults[i]);
        } else if (manager == NULL) {
            __DropRecord(index, unit, &faults[i]);
        } else {
            __ReportRecord(index, unit, manager, &faults[i]);
        }
    }
}

// The unit can no longer be trusted to translate or to report. The failure
// is logged once, and the recovery groups of every domain on the unit are
// blocked, which queues the stop events that deviced already handles.
// Without a live manager there is nothing to block. Before deviced creates
// its manager no domain exists, and a closed manager blocked every group when
// it closed. A failed block is logged and not retried here. The DMA calls of
// deviced and the drivers check for failed units themselves
// (DMARecoveryCheckFailures) and run the same pass again.
static void
__HandleUnitFailure(
    _In_ uint32_t        index,
    _In_ DMAIOMMUUnit_t* unit,
    _In_ DMAManager_t*   manager)
{
    oserr_t status;

    ERROR("__HandleUnitFailure: IOMMU unit %u (%p) has failed and is no longer polled", index, (void*)unit);

    if (manager == NULL) {
        TRACE("__HandleUnitFailure: no DMA manager is live, so no device behind IOMMU unit %u is stopped", index);
    } else {
        status = DMARecoveryBlockFailedUnits(manager);
        if (status != OS_EOK) {
            ERROR("__HandleUnitFailure: blocking the devices behind IOMMU unit %u failed: %u", index, status);
        }
    }

    g_faultUnits[index].State = __IOMMU_FAULT_UNIT_FAILED;
}

// Polls one unit until a call returns fewer records than the buffer holds,
// the unit fails or the call returns another status. A full buffer means that
// more records may wait in the unit. The number of calls has no limit, as
// decided for B7 of docs/iommu-patch-4b.md.
static void
__PollUnit(
    _In_ uint32_t      index,
    _In_ DMAManager_t* manager)
{
    DMAIOMMUFault_t faults[DMA_IOMMU_FAULT_BATCH];
    DMAIOMMUUnit_t* unit;
    uint32_t        count;
    oserr_t         status;

    do {
        unit = NULL;
        count = 0;
        status = DMAIOMMUBootUnitsPoll(index, &unit, faults, DMA_IOMMU_FAULT_BATCH, &count);

        // No started unit has this index. That is normal, so nothing is logged.
        if (status == OS_ENOENT) {
            return;
        }

        // The records of a call are only read for the two statuses the poll
        // describes. A count above the buffer would read past its end.
        if ((status != OS_EOK && status != OS_ECANCELLED) || count > DMA_IOMMU_FAULT_BATCH) {
            ERROR("__PollUnit: polling IOMMU unit %u returned %u with %u records, the unit is no longer polled",
                  index, status, count);
            g_faultUnits[index].State = __IOMMU_FAULT_UNIT_STOPPED;
            return;
        }

        // Records written by the call that reports the failure are still
        // valid, so they are handled before the failure.
        __HandleRecords(index, unit, manager, faults, count);
        if (status == OS_ECANCELLED) {
            __HandleUnitFailure(index, unit, manager);
            return;
        }
    } while (count == DMA_IOMMU_FAULT_BATCH);
}

void
DMAIOMMUFaultWorkerRound(void)
{
    DMAManager_t* manager;

    // One manager reference serves the whole round and is given back before
    // the thread sleeps again. It is NULL until deviced has created and
    // published its manager, and after that manager has closed. A manager
    // that is created during the round is used from the next round on.
    manager = DMAManagerReferenceCurrent();

    for (uint32_t i = 0; i < DMA_IOMMU_MAX_UNITS; i++) {
        if (g_faultUnits[i].State != __IOMMU_FAULT_UNIT_POLLING) {
            continue;
        }
        __PollUnit(i, manager);
    }

    DMAManagerRelease(&manager);
}

// Entry of the iommu-faults thread. It never returns.
static void
__FaultWorker(
    _In_ void* argument)
{
    OSTimestamp_t deadline;
    oserr_t       status;

    _CRT_UNUSED(argument);

    for (;;) {
        // SchedulerSleep takes a wall-clock deadline. If the wall clock jumps
        // forward during a sleep, for example when the boot-time clock sync
        // finishes, that sleep only ends early.
        SystemTimerGetWallClockTime(&deadline);
        OSTimestampAddNsec(&deadline, &deadline, DMA_IOMMU_FAULT_POLL_PERIOD_NS);

        // OS_EOK: the thread slept until the deadline. OS_EINTERRUPTED: the
        // thread was woken early. A round is safe at any time, so both go on
        // with the round. SchedulerSleep only fails for a NULL deadline, which
        // cannot happen here. Such a failure is logged, and the round still
        // runs so faults keep being reported.
        status = SchedulerSleep(&deadline);
        if (status != OS_EOK && status != OS_EINTERRUPTED) {
            ERROR("__FaultWorker: sleeping between two rounds failed: %u", status);
        }

        DMAIOMMUFaultWorkerRound();
    }
}

oserr_t
DMAIOMMUFaultWorkerStart(void)
{
    int     expected = __IOMMU_FAULT_WORKER_NONE;
    uuid_t  thread;
    oserr_t status;

    if (!atomic_compare_exchange_strong(&g_workerState, &expected, __IOMMU_FAULT_WORKER_RUNNING)) {
        ERROR("DMAIOMMUFaultWorkerStart: the IOMMU fault worker is already running");
        return OS_EBUSY;
    }

    status = ThreadCreate(
        "iommu-faults",
        __FaultWorker,
        NULL,
        THREADING_KERNELMODE,
        UUID_INVALID,
        0,
        0,
        &thread
    );
    if (status != OS_EOK) {
        // No thread exists, so a later call may try again.
        atomic_store(&g_workerState, __IOMMU_FAULT_WORKER_NONE);
        ERROR("DMAIOMMUFaultWorkerStart: creating the iommu-faults thread failed: %u", status);
        return status;
    }
    return OS_EOK;
}
