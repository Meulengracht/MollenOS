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
 * the iommu-start thread, and polls a started unit by index for the fault
 * worker. Progress of the start is kept in the shared start state of
 * memory/dma/iommu-start.c.
 */

#include <debug.h>
#include <stdatomic.h>
#include <threading.h>

#include "../iommu-faults.h"
#include "../iommu-start.h"
#include "boot-units.h"

// One unit in the list. Ops and Unit are written once by DMAIOMMUBootUnitsAdd
// and do not change after that. State is atomic, because a route lookup may
// read it on any thread while the start thread changes it.
typedef struct __BootUnit {
    const DMAIOMMUBootUnitOps_t*        Ops;
    void*                               Unit;
    _Atomic(enum DMAIOMMUBootUnitState) State;
} __BootUnit_t;

// The records are added on the boot core during discovery, before any other
// thread exists. After that only the iommu-start thread writes their State.
// g_bootUnitCount does not change once discovery is done, so it needs no lock.
static __BootUnit_t g_bootUnits[DMA_IOMMU_MAX_UNITS];
static uint32_t     g_bootUnitCount;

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

// Entry of the iommu-start thread. Finish is called after every unit record
// is written. A caller that sees the finished state in the start wait then
// also sees which units started. The fault worker is started last and only
// when a unit started, because only a started unit has records to read.
static void
__StartUnits(
    _In_ void* argument)
{
    oserr_t status;

    _CRT_UNUSED(argument);

    __StartWaitingUnits();
    status = DMAIOMMUStartFinish();
    if (status != OS_EOK) {
        ERROR("__StartUnits: recording that unit start finished failed: %u", status);
    }

    if (!__AnyUnitIn(DMAIOMMUBootUnitStarted)) {
        TRACE("__StartUnits: no IOMMU unit started, the fault worker is not needed");
        return;
    }

    // Without the worker, device faults and unit failures are not reported.
    // The mapping and connection paths still see a failed unit while they
    // wait for it, so the boot continues.
    status = DMAIOMMUFaultWorkerStart();
    if (status != OS_EOK) {
        ERROR("__StartUnits: starting the IOMMU fault worker failed, faults of started units are not reported: %u",
              status);
        return;
    }
    DEBUG("__StartUnits: the IOMMU fault worker polls the started units");
}

void
DMAIOMMUBootUnitsStart(void)
{
    uuid_t  thread;
    oserr_t status;
    oserr_t finishStatus;

    if (!__AnyUnitIn(DMAIOMMUBootUnitWaiting)) {
        TRACE("DMAIOMMUBootUnitsStart: no IOMMU unit waits to be started");
        return;
    }

    // The order matters. Begin fixes the shared deadline and marks start as
    // running before the thread exists, so the thread can never finish
    // before start has begun.
    status = DMAIOMMUStartBegin();
    if (status != OS_EOK) {
        ERROR("DMAIOMMUBootUnitsStart: unit start could not begin, no IOMMU unit will be started: %u", status);
        return;
    }

    status = ThreadCreate(
        "iommu-start",
        __StartUnits,
        NULL,
        THREADING_KERNELMODE,
        UUID_INVALID,
        0,
        0,
        &thread
    );
    if (status != OS_EOK) {
        ERROR("DMAIOMMUBootUnitsStart: creating the iommu-start thread failed, no IOMMU unit will be started: %u",
              status);

        // No thread will finish start, so finish it here. Otherwise every
        // caller of DMAIOMMUStartWait would wait for the whole deadline.
        finishStatus = DMAIOMMUStartFinish();
        if (finishStatus != OS_EOK) {
            ERROR("DMAIOMMUBootUnitsStart: recording that unit start finished failed: %u", finishStatus);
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
    _In_  uint32_t              index,
    _Out_ struct DMAIOMMUUnit** unitOut)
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
    _In_  uint32_t              index,
    _Out_ struct DMAIOMMUUnit** unitOut,
    _Out_ struct DMAIOMMUFault* faults,
    _In_  uint32_t              capacity,
    _Out_ uint32_t*             countOut)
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
