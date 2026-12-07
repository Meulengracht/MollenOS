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
 * The IOMMU units that the kernel starts at boot, shared by every
 * architecture. ArchIommuDiscover adds each unit that passed the start rules
 * of its architecture. DMAIOMMUBootUnitsStart then starts them in the
 * iommu-start kernel thread, and the fault worker polls the started units by
 * index. The architecture asks the list whether a unit waits or has started
 * when it answers the route questions (dma/iommu.h). See
 * docs/iommu-patch-5a.md (C10) and docs/iommu-patch-4b.md (B2 and B7).
 */

#ifndef __DMA_IOMMU_BOOT_UNITS_H__
#define __DMA_IOMMU_BOOT_UNITS_H__

#include <os/osdefs.h>
#include <dma/iommu.h>

// State of one unit in the list. Every unit starts as Waiting when it is
// added, and only the iommu-start thread moves it on.
enum DMAIOMMUBootUnitState {
    DMAIOMMUBootUnitWaiting,    // Added by discovery. The start thread has not handled it yet.
    DMAIOMMUBootUnitStarted,    // Its Start call succeeded. The unit translates DMA.
    DMAIOMMUBootUnitStartFailed // Its Start call failed. Devices behind it get no DMA.
};

/**
 * @brief What the shared boot code needs from one discovered unit.
 *
 * The architecture passes one of these for each unit it adds. The table and
 * the unit must stay valid until shutdown, because a unit in the list is
 * never removed.
 */
typedef struct DMAIOMMUBootUnitOps {
    // Starts the unit. Called once from the iommu-start thread.
    oserr_t (*Start)(void* unit);
    // Reads up to capacity fault records. Same contract as the backend poll.
    oserr_t (*Poll)(void* unit, struct DMAIOMMUFault* faults,
                    uint32_t capacity, uint32_t* countOut);
    // The DMA layer's unit, for fault reports and failure handling.
    struct DMAIOMMUUnit* (*GetBackend)(void* unit);
} DMAIOMMUBootUnitOps_t;

/**
 * @brief Adds one unit to the list. Called by ArchIommuDiscover for each unit that passed its start rules.
 *
 * Call on the boot core during discovery, before DMAIOMMUBootUnitsStart runs.
 * The unit is added as DMAIOMMUBootUnitWaiting. Indexes are handed out in the
 * order of the calls, from 0 to DMA_IOMMU_MAX_UNITS - 1. Log lines of the list
 * and of the fault worker name a unit by this index, so the architecture
 * should log which hardware unit got which index.
 *
 * @param ops      Calls for the unit. All three must be set.
 * @param unit     The architecture's unit. Passed unchanged to every call in ops.
 * @param indexOut Receives the index of the unit.
 * @return OS_EOK on success. OS_EINVALPARAMS if an argument or a call in ops
 *         is NULL. OS_ENOTSUPPORTED if the list already holds
 *         DMA_IOMMU_MAX_UNITS units. Nothing is added on failure.
 */
KERNELABI oserr_t KERNELAPI
DMAIOMMUBootUnitsAdd(
    _In_  const DMAIOMMUBootUnitOps_t* ops,
    _In_  void*                        unit,
    _Out_ uint32_t*                    indexOut);

/**
 * @brief Begins the boot-time start of the units in the list.
 *
 * Call once on the boot core, right before the bootstrapper is spawned. When
 * at least one unit waits, this begins the shared start state
 * (DMAIOMMUStartBegin) and creates the iommu-start kernel thread, which
 * starts the units beside early userspace. Callers that need a started unit
 * wait with DMAIOMMUStartWait. Does nothing when no unit waits.
 *
 * The thread starts each waiting unit through its Start call and records the
 * result. It finishes the start state (DMAIOMMUStartFinish) after every
 * record is written, and starts the fault worker (DMAIOMMUFaultWorkerStart)
 * only when at least one unit started. Failures are logged, the units
 * involved stay unstarted, and the boot always continues.
 */
KERNELABI void KERNELAPI
DMAIOMMUBootUnitsStart(void);

/**
 * @brief Reads the state of the unit at one index.
 *
 * May be called from any thread. Before DMAIOMMUBootUnitsStart every unit is
 * DMAIOMMUBootUnitWaiting. While the start thread runs, a unit can change
 * from waiting to started or to start failed at any moment. Wait with
 * DMAIOMMUStartWait first to get the final state.
 *
 * @param index    Index from DMAIOMMUBootUnitsAdd.
 * @param stateOut Receives the state. Unchanged on failure.
 * @return OS_EOK on success. OS_EINVALPARAMS if stateOut is NULL. OS_ENOENT
 *         if no unit has this index.
 */
KERNELABI oserr_t KERNELAPI
DMAIOMMUBootUnitsGetState(
    _In_  uint32_t                    index,
    _Out_ enum DMAIOMMUBootUnitState* stateOut);

/**
 * @brief Gets the DMA layer's unit of the started unit at one index.
 *
 * May be called from any thread. Never blocks. Wait with DMAIOMMUStartWait
 * first, or a unit that is still starting is reported as not started.
 *
 * @param index   Index from DMAIOMMUBootUnitsAdd.
 * @param unitOut Receives the unit from the GetBackend call. Unchanged on
 *                failure.
 * @return OS_EOK on success. OS_EINVALPARAMS if unitOut is NULL. OS_ENOENT if
 *         no unit has this index, or if the unit there has not started.
 */
KERNELABI oserr_t KERNELAPI
DMAIOMMUBootUnitsGetStartedUnit(
    _In_  uint32_t              index,
    _Out_ struct DMAIOMMUUnit** unitOut);

/**
 * @brief Reads the fault records of the started unit at one index.
 *
 * Polls the unit once through its Poll call. The fault worker calls this for
 * every index from 0 to DMA_IOMMU_MAX_UNITS - 1 (docs/iommu-patch-4b.md,
 * B7). Call from thread context with no lock held. The unit takes its own
 * lock.
 *
 * A unit writes one record for each device access it refused, and one
 * DMAIOMMUFaultReportsLost record when it had to drop records. When the call
 * returns capacity records, more may be waiting, and the caller should poll
 * again.
 *
 * @param index    Index of the unit, from 0 to DMA_IOMMU_MAX_UNITS - 1.
 * @param unitOut  Receives the DMA layer's unit, the one DMAManagerReportFault
 *                 takes. Set for every status except OS_ENOENT and
 *                 OS_EINVALPARAMS.
 * @param faults   Receives up to capacity fault records.
 * @param capacity Number of records faults can hold. Must be at least 1.
 * @param countOut Receives the number of records written.
 * @return OS_EOK while the unit is healthy, also when records were written.
 *         OS_ENOENT when no started unit has this index: the index is past
 *         the list, or the unit there is still waiting to be started or
 *         failed to start. *countOut is 0 then. OS_ECANCELLED once the unit
 *         has failed. Records written in the same call are still valid.
 *         OS_EINVALPARAMS if an output is NULL or capacity is 0. Another
 *         error from the unit's Poll call is passed on unchanged.
 */
KERNELABI oserr_t KERNELAPI
DMAIOMMUBootUnitsPoll(
    _In_  uint32_t              index,
    _Out_ struct DMAIOMMUUnit** unitOut,
    _Out_ struct DMAIOMMUFault* faults,
    _In_  uint32_t              capacity,
    _Out_ uint32_t*             countOut);

#endif //!__DMA_IOMMU_BOOT_UNITS_H__
