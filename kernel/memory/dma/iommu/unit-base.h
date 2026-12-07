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
 * IOMMU Unit Lifecycle Interface
 * Start, health poll, teardown and the failure latch of one IOMMU hardware
 * unit. Each IOMMU backend embeds DMAIOMMUUnitBase_t in its unit record and
 * passes its hardware steps in as callbacks. This code never touches a
 * register. The backend maps the registers through a call it passes to
 * DMAIOMMUUnitBaseInitialize, and all register access stays in the backend.
 */

#ifndef __DMA_IOMMU_UNIT_BASE_H__
#define __DMA_IOMMU_UNIT_BASE_H__

#include <ds/list.h>
#include <stdatomic.h>

#include "memory.h"
#include "../backend.h"

// Lifecycle states of one IOMMU hardware unit.
enum DMAIOMMUUnitBaseState {
    DMAIOMMUUnitBaseProbed,      // Register window mapped. Hardware is untouched.
    DMAIOMMUUnitBaseStarting,    // One thread won the start and is configuring hardware.
    DMAIOMMUUnitBaseReady,       // Hardware initialized and translating DMA.
    DMAIOMMUUnitBaseStartFailed, // Start failed. The unit cannot serve DMA.
    DMAIOMMUUnitBaseClosing      // Teardown has started. Polling and new work are blocked.
};

/**
 * @brief Lifecycle state that every IOMMU backend embeds in its unit record.
 *
 * State may be read atomically without a lock. All other mutable fields must
 * be accessed under Backend's unit mutex, which generic DMA callbacks already
 * hold and native unit helpers acquire directly.
 *
 * RegisterBase and RegisterLength give the physical register window of the
 * unit. It is mapped once by DMAIOMMUUnitBaseInitialize, and Registers holds
 * the kernel virtual address of that mapping. Log lines name the unit by
 * RegisterBase.
 *
 * CompletionUnreliable acts as a one-way safety switch: if hardware stalls or
 * internal table tracking breaks, setting it prevents Destroy from releasing
 * control memory that the IOMMU might still be reading. Zero-initialize the
 * struct before calling DMAIOMMUUnitBaseInitialize.
 */
typedef struct DMAIOMMUUnitBase {
    uint64_t                            RegisterBase;         // Physical address of the register window.
    uint64_t                            RegisterLength;       // Length of the register window in bytes.
    uintptr_t                           Registers;            // Kernel virtual mapping of the register window.
    DMAIOMMUUnit_t*                     Backend;              // Generic DMA unit holding the lock and unit health.
    _Atomic(enum DMAIOMMUUnitBaseState) State;                // Current lifecycle state.
    bool                                CompletionUnreliable; // True when hardware may still access control memory.
    DMAIOMMUMemory_t                    Memory;               // Pre-allocated control memory pool for tables and queues.
    list_t                              Spaces;               // Active translation address spaces on this unit.
} DMAIOMMUUnitBase_t;

/**
 * @brief Backend callback run inside the unit mutex for start, polling, or teardown.
 *
 * @param unit Pointer to the backend's enclosing unit struct.
 * @return OS_EOK on success, or an error describing why the hardware step failed.
 */
typedef oserr_t (*DMAIOMMUUnitBaseStep_t)(
    _In_ void* unit);

/**
 * @brief Backend call that maps the register window of a unit.
 *
 * The mapping must use the memory type that the architecture needs for device
 * registers, and it must stay valid for as long as the unit exists.
 *
 * @param registerBase   Physical address of the register window.
 * @param registerLength Length of the register window in bytes.
 * @return The kernel virtual address of the first register byte, or zero if
 *         the window can't be mapped.
 */
typedef uintptr_t (*DMAIOMMUUnitBaseMapRegisters_t)(
    _In_ uint64_t registerBase,
    _In_ uint64_t registerLength);

/**
 * @brief Saves the register window of the unit and maps it.
 *
 * Pass a zeroed base struct. Leaves hardware registers untouched and sets
 * State to DMAIOMMUUnitBaseProbed. The backend creates the generic DMA unit
 * (Backend) afterwards.
 *
 * @param base           Zeroed unit state to initialize.
 * @param registerBase   Physical address of the register window.
 * @param registerLength Length of the register window in bytes.
 * @param mapRegisters   Backend call that maps the register window.
 * @return OS_EOK on success, or OS_EOOM if mapping the register window fails.
 */
KERNELABI oserr_t KERNELAPI
DMAIOMMUUnitBaseInitialize(
    _In_ DMAIOMMUUnitBase_t*            base,
    _In_ uint64_t                       registerBase,
    _In_ uint64_t                       registerLength,
    _In_ DMAIOMMUUnitBaseMapRegisters_t mapRegisters);

/**
 * @brief Runs the backend start callback once and moves the unit to Ready.
 *
 * Uses an atomic compare-and-swap so only one caller moves the unit from
 * Probed to Starting. If already Ready, returns the generic unit's health
 * status. Sets State to DMAIOMMUUnitBaseReady on success or
 * DMAIOMMUUnitBaseStartFailed on error.
 *
 * @param base  Unit state previously initialized by DMAIOMMUUnitBaseInitialize.
 * @param start Backend hardware initialization routine.
 * @param unit  Backend unit pointer passed to start.
 * @return OS_EOK on success, OS_EBUSY if another thread is starting or tearing
 *         down, OS_ECANCELLED if an earlier start failed, or start's error code.
 */
KERNELABI oserr_t KERNELAPI
DMAIOMMUUnitBaseStart(
    _In_ DMAIOMMUUnitBase_t*    base,
    _In_ DMAIOMMUUnitBaseStep_t start,
    _In_ void*                  unit);

/**
 * @brief Polls unit health and pending faults under the unit mutex.
 *
 * Skips polling while the unit is Probed, Starting, or Closing. If the start
 * failed earlier, still runs poll to inspect and acknowledge hardware faults,
 * but reports OS_EBUSY instead of OS_EOK so a broken unit never reads healthy.
 *
 * @param base Unit state to poll.
 * @param poll Backend polling routine.
 * @param unit Pointer passed to poll unchanged. This is the backend unit, or
 *             a backend request that names the unit.
 * @return OS_EOK if healthy and Ready, OS_EBUSY if not started, closing, or
 *         failed at start, or the error returned by poll.
 */
KERNELABI oserr_t KERNELAPI
DMAIOMMUUnitBasePoll(
    _In_ DMAIOMMUUnitBase_t*    base,
    _In_ DMAIOMMUUnitBaseStep_t poll,
    _In_ void*                  unit);

/**
 * @brief Tears down the IOMMU unit and destroys its generic DMA unit.
 *
 * Refuses teardown with OS_EBUSY while translation spaces are still open or
 * the start is running. If CompletionUnreliable is set or the control memory
 * pool failed, returns OS_ECANCELLED without calling teardown so hardware
 * cannot read freed control pages. If teardown itself returns an error, the
 * caller may retry later. Free backend storage only after OS_EOK.
 *
 * @param base     Unit state to tear down.
 * @param teardown Backend hardware shutdown and memory cleanup routine.
 * @param unit     Backend unit pointer passed to teardown.
 * @return OS_EOK on success, OS_EBUSY if still active, OS_ECANCELLED if control
 *         memory must stay pinned, or the error from teardown or unit destruction.
 */
KERNELABI oserr_t KERNELAPI
DMAIOMMUUnitBaseDestroy(
    _In_ DMAIOMMUUnitBase_t*    base,
    _In_ DMAIOMMUUnitBaseStep_t teardown,
    _In_ void*                  unit);

/**
 * @brief Permanently marks a unit unreliable and fails its generic DMA unit.
 *
 * Hold the unit mutex and log the underlying reason before calling this. Once
 * marked, queue and register operations stop and DMAIOMMUUnitBaseDestroy keeps
 * control memory allocated so hardware can never access freed pages.
 *
 * @param base   Unit state to mark failed.
 * @param status Failure status to record on the generic DMA unit.
 * @return Returns status unchanged for caller convenience.
 */
KERNELABI oserr_t KERNELAPI
DMAIOMMUUnitBaseFail(
    _In_ DMAIOMMUUnitBase_t* base,
    _In_ oserr_t             status);

/**
 * @brief Fail hook of the page table builder (DMAIOMMUPageTableConfig_t.Fail).
 *
 * @param context Pointer to the unit's DMAIOMMUUnitBase_t.
 * @param status  Failure status reported by the page table builder.
 */
KERNELABI void KERNELAPI
DMAIOMMUUnitBasePageTableFail(
    _In_ void*   context,
    _In_ oserr_t status);

/**
 * @brief Checks whether the unit finished its start and has not begun closing.
 *
 * Safe to call without holding the unit mutex.
 *
 * @param base Unit state to inspect.
 * @return true if State is DMAIOMMUUnitBaseReady, false otherwise.
 */
KERNELABI bool KERNELAPI
DMAIOMMUUnitBaseIsReady(
    _In_ DMAIOMMUUnitBase_t* base);

#endif //!__DMA_IOMMU_UNIT_BASE_H__
