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
 * Kernel-internal locked and health-checked dispatch wrappers for DMAIOMMUUnit.
 * Keeps unit mutex locking, space counting, timeout lookup, and backend
 * callback dispatch inside kernel/memory/dma/iommu/unit.c so upper DMA layers
 * never dereference struct DMAIOMMUUnit directly.
 */

#ifndef __DMA_IOMMU_UNIT_H__
#define __DMA_IOMMU_UNIT_H__

#include <dma/iommu/backend.h>

/**
 * @brief Reports how far a locked hardware operation progressed.
 *
 * NotStarted: Unit was already failed (or inputs were invalid) before the
 *             backend callback ran. Hardware state was untouched.
 * Attempted:  The backend callback started, then failed or the unit failed
 *             before completion. Partial hardware state may exist.
 * Completed:  The backend callback returned OS_EOK and the unit stayed healthy.
 */
enum DMAIOMMUOperationOutcome {
    DMAIOMMUOperationNotStarted,
    DMAIOMMUOperationAttempted,
    DMAIOMMUOperationCompleted
};

/**
 * @brief Controls whether DMAIOMMUUnitDestroyHardwareIDs disconnects hardware first.
 *
 * Skip:     Hardware routes were never programmed (Prepared or already Disconnected).
 *           Runs DestroyHardwareIDs software cleanup even on a failed unit.
 * Required: Hardware routes may exist. Runs DisconnectHardwareIDs while healthy
 *           before DestroyHardwareIDs under the same unit lock hold.
 */
enum DMAIOMMUDisconnectMode {
    DMAIOMMUDisconnectSkip,
    DMAIOMMUDisconnectRequired
};

/**
 * @brief Reserves one space slot on unit under unit->Lock.
 *
 * Checks that unit is healthy and that its active space count has room before
 * incrementing the count. Call DMAIOMMUUnitDestroySpace to release the slot.
 *
 * @param unit Live IOMMU unit.
 * @return OS_EOK, OS_EINVALPARAMS for NULL, OS_ECANCELLED if unit failed, or
 *         OS_EOVERFLOW if the space counter is full.
 */
KERNELAPI oserr_t KERNELABI
DMAIOMMUUnitReserveSpaceSlot(
    _In_ DMAIOMMUUnit_t* unit);

/**
 * @brief Creates a backend translation space under unit->Lock with health checks.
 *
 * Checks unit health before and after calling Ops.CreateSpace.
 *
 * @param unit            Live IOMMU unit with a reserved space slot.
 * @param backendSpaceOut Receives the backend space pointer on success.
 * @return OS_EOK, OS_EINVALPARAMS, OS_ECANCELLED if unit failed, or the backend error.
 */
KERNELAPI oserr_t KERNELABI
DMAIOMMUUnitCreateSpace(
    _In_    DMAIOMMUUnit_t* unit,
    _InOut_ void**          backendSpaceOut);

/**
 * @brief Destroys an optional backend space and releases one space slot under unit->Lock.
 *
 * If *backendSpace is non-NULL, calls Ops.DestroySpace and clears *backendSpace.
 * Decrements unit->Spaces afterward.
 *
 * @param unit         IOMMU unit holding the space slot.
 * @param backendSpace Pointer to the backend space handle (may point to NULL).
 */
KERNELAPI void KERNELABI
DMAIOMMUUnitDestroySpace(
    _In_    DMAIOMMUUnit_t* unit,
    _InOut_ void**          backendSpace);

/**
 * @brief Prepares a backend mapping under unit->Lock with before/after health checks.
 *
 * @param unit              Live IOMMU unit.
 * @param backendSpace      Backend space returned by DMAIOMMUUnitCreateSpace.
 * @param config            Mapping parameters kept valid until DestroyMapping.
 * @param backendMappingOut Receives the backend mapping pointer on success.
 * @return OS_EOK, OS_ECANCELLED if unit failed, or the backend error.
 */
KERNELAPI oserr_t KERNELABI
DMAIOMMUUnitPrepareMapping(
    _In_    DMAIOMMUUnit_t*                unit,
    _In_    void*                          backendSpace,
    _In_    const DMAIOMMUMappingConfig_t* config,
    _InOut_ void**                         backendMappingOut);

/**
 * @brief Installs a prepared backend mapping under unit->Lock.
 *
 * Checks unit health under unit->Lock before marking *outcomeOut as Attempted,
 * so a pre-failed unit leaves the outcome at NotStarted. Passes the unit's
 * CompletionTimeoutNs to Ops.InstallMapping and rechecks unit health afterward.
 *
 * @param unit           Live IOMMU unit.
 * @param backendSpace   Backend space handle.
 * @param backendMapping Prepared backend mapping handle.
 * @param outcomeOut     Receives how far installation progressed.
 * @return OS_EOK on completion, OS_ECANCELLED if unit failed, or the backend error.
 */
KERNELAPI oserr_t KERNELABI
DMAIOMMUUnitInstallMapping(
    _In_  DMAIOMMUUnit_t*                unit,
    _In_  void*                          backendSpace,
    _In_  void*                          backendMapping,
    _Out_ enum DMAIOMMUOperationOutcome* outcomeOut);

/**
 * @brief Removes an installed or partially installed backend mapping under unit->Lock.
 *
 * Checks unit health under unit->Lock before marking *outcomeOut as Attempted.
 * Passes the unit's CompletionTimeoutNs to Ops.RemoveMapping and rechecks unit
 * health afterward.
 *
 * @param unit           Live IOMMU unit.
 * @param backendSpace   Backend space handle.
 * @param backendMapping Backend mapping handle to remove.
 * @param outcomeOut     Receives how far removal progressed.
 * @return OS_EOK on completion, OS_ECANCELLED if unit failed, or the backend error.
 */
KERNELAPI oserr_t KERNELABI
DMAIOMMUUnitRemoveMapping(
    _In_  DMAIOMMUUnit_t*                unit,
    _In_  void*                          backendSpace,
    _In_  void*                          backendMapping,
    _Out_ enum DMAIOMMUOperationOutcome* outcomeOut);

/**
 * @brief Frees a backend mapping record under unit->Lock and clears *backendMapping.
 *
 * Does nothing if backendMapping or *backendMapping is NULL.
 *
 * @param unit           IOMMU unit.
 * @param backendSpace   Backend space handle.
 * @param backendMapping Address of the backend mapping handle.
 */
KERNELAPI void KERNELABI
DMAIOMMUUnitDestroyMapping(
    _In_        DMAIOMMUUnit_t* unit,
    _In_        void*           backendSpace,
    _InOut_Opt_ void**          backendMapping);

/**
 * @brief Reserves hardware IDs on a backend space under unit->Lock.
 *
 * Checks unit health before and after Ops.PrepareHardwareIDs. If the unit fails
 * after PrepareHardwareIDs succeeds, *connectionOut remains non-NULL so the
 * caller cleans it up with DMAIOMMUUnitDestroyHardwareIDs.
 *
 * @param unit            Live IOMMU unit.
 * @param backendSpace    Backend space handle.
 * @param hardwareIDs     Array of unit-local hardware IDs.
 * @param hardwareIDCount Number of entries in hardwareIDs.
 * @param connectionOut   Receives the backend connection record.
 * @return OS_EOK, OS_ECANCELLED if unit failed, or the backend error.
 */
KERNELAPI oserr_t KERNELABI
DMAIOMMUUnitPrepareHardwareIDs(
    _In_    DMAIOMMUUnit_t* unit,
    _In_    void*           backendSpace,
    _In_    const uint32_t* hardwareIDs,
    _In_    uint32_t        hardwareIDCount,
    _InOut_ void**          connectionOut);

/**
 * @brief Routes prepared hardware IDs to a backend space under unit->Lock.
 *
 * Checks unit health before and after Ops.ConnectHardwareIDs.
 *
 * @param unit         Live IOMMU unit.
 * @param backendSpace Backend space handle.
 * @param connection   Prepared backend connection record.
 * @return OS_EOK, OS_ECANCELLED if unit failed, or the backend error.
 */
KERNELAPI oserr_t KERNELABI
DMAIOMMUUnitConnectHardwareIDs(
    _In_ DMAIOMMUUnit_t* unit,
    _In_ void*           backendSpace,
    _In_ void*           connection);

/**
 * @brief Optionally disconnects and destroys a hardware ID connection under one unit->Lock hold.
 *
 * When mode is DMAIOMMUDisconnectRequired, checks unit health, calls
 * Ops.DisconnectHardwareIDs, and rechecks unit health before calling
 * Ops.DestroyHardwareIDs. Clears *connection to NULL only when cleanup finishes
 * completely. On error, *connection stays intact for retry.
 *
 * @param unit         IOMMU unit.
 * @param backendSpace Backend space handle.
 * @param connection   Address of the backend connection handle.
 * @param mode         Whether hardware disconnect must run before software destroy.
 * @param outcomeOut   Optional output receiving disconnect/destroy progress.
 * @return OS_EOK on success, OS_ECANCELLED if unit failed during required disconnect,
 *         or the backend disconnect error.
 */
KERNELAPI oserr_t KERNELABI
DMAIOMMUUnitDestroyHardwareIDs(
    _In_      DMAIOMMUUnit_t*                unit,
    _In_      void*                          backendSpace,
    _InOut_   void**                         connection,
    _In_      enum DMAIOMMUDisconnectMode    mode,
    _Out_Opt_ enum DMAIOMMUOperationOutcome* outcomeOut);

#endif //!__DMA_IOMMU_UNIT_H__
