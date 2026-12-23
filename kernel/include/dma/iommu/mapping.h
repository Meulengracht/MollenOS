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
 * IOMMU Mapping Steps Interface
 * Install, remove and destroy steps of one DMA mapping, for IOMMU backends
 * that build their tables with the shared page table builder. Install writes
 * the leaf entries and invalidates the unit's TLB. Remove waits for an
 * invalidation that install left unfinished, clears the leaf entries and
 * invalidates again. Every step can stop on a timeout, and the next call goes
 * on from the step that stopped. The backend reserves the table pages itself
 * with DMAIOMMUPageTableMappingReserve and hands in four calls for the parts
 * that touch its hardware: an optional wait before table entries change, an
 * error check, the invalidation and a query of the invalidation record.
 */

#ifndef __DMA_IOMMU_MAPPING_H__
#define __DMA_IOMMU_MAPPING_H__

#include <dma/iommu/deadline.h>
#include <dma/iommu/page-table.h>

// Steps of one mapping, in the order they happen. A removal step that stopped
// on a timeout leaves the phase as it is, so the next remove call starts there.
enum DMAIOMMUTableMappingPhase {
    DMAIOMMUTableMappingPrepared,    // Table pages reserved. No leaf entry written.
    DMAIOMMUTableMappingInstalling,  // Install started. Leaves may be written and an invalidation sent.
    DMAIOMMUTableMappingInstalled,   // Leaves written and the TLB invalidation finished.
    DMAIOMMUTableMappingWaitInstall, // Removing: waiting for an invalidation that install sent.
    DMAIOMMUTableMappingClearLeaves, // Removing: clearing the leaf entries.
    DMAIOMMUTableMappingInvalidate,  // Removing: leaves cleared, waiting for the TLB invalidation.
    DMAIOMMUTableMappingRemoved      // Leaves cleared and the TLB invalidation finished.
};

// Tells the backend's Invalidate call which invalidation to run.
enum DMAIOMMUTableMappingInvalidation {
    // Table entries just changed. Set up a new invalidation in the record, send
    // it and wait for it. Whatever the record held before is replaced.
    DMAIOMMUTableMappingInvalidationNew,
    // Go on with the invalidation an earlier call set up in the record. Send it
    // if it was not sent yet, then wait for it.
    DMAIOMMUTableMappingInvalidationContinue
};

/**
 * @brief State of one mapping, embedded in the mapping record of a backend.
 *
 * Table holds the page table state of the mapping: its configuration, the
 * table pages set aside for it and how many bytes have leaf entries. Phase
 * says how far install or remove got. The backend zeroes the record before it
 * reserves the table pages, which leaves Phase at DMAIOMMUTableMappingPrepared.
 * The invalidation record (the hardware command or ticket that install and
 * remove wait for) stays in the backend's own mapping record.
 */
typedef struct DMAIOMMUTableMapping {
    DMAIOMMUPageTableMapping_t     Table;
    enum DMAIOMMUTableMappingPhase Phase;
} DMAIOMMUTableMapping_t;

/**
 * @brief The four backend calls the mapping steps need.
 *
 * Every call gets the space pointer that the backend passed to install or
 * remove, and runs with the unit mutex held.
 *
 * WaitReady is optional and may be NULL. It waits until deadline for earlier
 * work of the unit that must be finished before table entries change. The
 * MMU-500 waits here for an earlier global TLB sync.
 *
 * Check looks for unit errors. Install calls it before each leaf entry is
 * written. Remove does not call it, so a mapping can still be removed after
 * the unit reported an error.
 *
 * Invalidate sends the TLB invalidation of the address space and waits for it
 * until deadline. invalidation points to the backend's invalidation record,
 * and start says whether to set up a new invalidation or go on with the one
 * already in the record. A call that stopped on a timeout must leave the
 * record so that a later call with DMAIOMMUTableMappingInvalidationContinue
 * finishes the same invalidation and never sends it twice.
 *
 * IsWaiting reports whether the invalidation record was sent to the unit and
 * may not have finished.
 */
typedef struct DMAIOMMUTableMappingOps {
    oserr_t (*WaitReady)(void* space, const DMAIOMMUDeadline_t* deadline);
    oserr_t (*Check)(void* space);
    oserr_t (*Invalidate)(void* space, void* invalidation, enum DMAIOMMUTableMappingInvalidation start,
                          const DMAIOMMUDeadline_t* deadline);
    bool    (*IsWaiting)(const void* invalidation);
} DMAIOMMUTableMappingOps_t;

/**
 * @brief Writes the leaf entries of a prepared mapping and invalidates the TLB.
 *
 * Hold the unit mutex. Runs these steps in order:
 * 1. Moves the mapping from Prepared to Installing and starts the deadline.
 * 2. Calls WaitReady, if the backend has one.
 * 3. Writes the leaf entries. Before each leaf it checks the deadline first
 *    and then calls Check. After the last leaf, the reserved table pages that
 *    were not needed go back to the table memory pool.
 * 4. Runs the unit's barrier, so the unit sees the new entries.
 * 5. Calls Invalidate with DMAIOMMUTableMappingInvalidationNew.
 * 6. Moves the mapping to Installed.
 *
 * Install cannot be retried. When a step fails, the mapping stays in
 * Installing and the caller must remove it, which clears whatever was written.
 *
 * @param table        Page table of the address space.
 * @param mapping      Mapping state, in phase Prepared.
 * @param ops          Backend calls.
 * @param space        Backend space, passed to every backend call.
 * @param invalidation Backend invalidation record of this mapping.
 * @param timeoutNs    Time limit of this call in nanoseconds (1 to DMA_IOMMU_WAIT_MAX_NS).
 * @return OS_EOK when the mapping is installed, OS_EBUSY when it was not in
 *         phase Prepared, OS_ETIMEOUT when the deadline passed, or the error
 *         of the deadline, of a backend call or of the page table builder.
 */
KERNELABI oserr_t KERNELAPI
DMAIOMMUTableMappingInstall(
    _In_ DMAIOMMUPageTable_t*             table,
    _In_ DMAIOMMUTableMapping_t*          mapping,
    _In_ const DMAIOMMUTableMappingOps_t* ops,
    _In_ void*                            space,
    _In_ void*                            invalidation,
    _In_ uint64_t                         timeoutNs);

/**
 * @brief Clears the leaf entries of a mapping and invalidates the TLB.
 *
 * Hold the unit mutex. Returns OS_EOK at once when the mapping is already
 * removed. Otherwise starts the deadline, calls WaitReady if the backend has
 * one, and then runs the remaining removal steps in order:
 * 1. WaitInstall: when IsWaiting reports that install sent an invalidation,
 *    waits for it with DMAIOMMUTableMappingInvalidationContinue.
 * 2. ClearLeaves: clears the written leaf entries, checking only the deadline
 *    before each leaf. Then runs the unit's barrier.
 * 3. Invalidate: calls Invalidate with DMAIOMMUTableMappingInvalidationNew
 *    right after the leaves were cleared, or with
 *    DMAIOMMUTableMappingInvalidationContinue when an earlier call cleared them.
 * When a step stops, the phase stays at that step and the next call goes on
 * from there.
 *
 * @param table        Page table of the address space.
 * @param mapping      Mapping state in any phase.
 * @param ops          Backend calls.
 * @param space        Backend space, passed to every backend call.
 * @param invalidation Backend invalidation record of this mapping.
 * @param timeoutNs    Time limit of this call in nanoseconds (1 to DMA_IOMMU_WAIT_MAX_NS).
 * @return OS_EOK when the mapping is removed, OS_ETIMEOUT when the deadline
 *         passed, or the error of the deadline, of a backend call or of the
 *         page table builder.
 */
KERNELABI oserr_t KERNELAPI
DMAIOMMUTableMappingRemove(
    _In_ DMAIOMMUPageTable_t*             table,
    _In_ DMAIOMMUTableMapping_t*          mapping,
    _In_ const DMAIOMMUTableMappingOps_t* ops,
    _In_ void*                            space,
    _In_ void*                            invalidation,
    _In_ uint64_t                         timeoutNs);

/**
 * @brief Returns the unused table pages of a mapping that was never installed or is removed.
 *
 * Hold the unit mutex. A mapping in any other phase may still have leaf
 * entries the unit can walk. Then this logs an error, fails the unit through
 * the Fail hook of the page table configuration and keeps the pages. When
 * this returns an error the backend must keep its mapping record allocated.
 *
 * @param table   Page table of the address space.
 * @param mapping Mapping state, in phase Prepared or Removed.
 * @return OS_EOK when the backend may free its mapping record, OS_EBUSY when
 *         the mapping is in another phase, or the error of
 *         DMAIOMMUPageTableMappingRelease.
 */
KERNELABI oserr_t KERNELAPI
DMAIOMMUTableMappingDestroy(
    _In_ DMAIOMMUPageTable_t*    table,
    _In_ DMAIOMMUTableMapping_t* mapping);

#endif //!__DMA_IOMMU_MAPPING_H__
