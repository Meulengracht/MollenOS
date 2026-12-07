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
 * IOMMU fault worker, shared by every architecture. One kernel thread,
 * iommu-faults, reads the fault records of every started IOMMU unit every
 * 100 ms with DMAIOMMUBootUnitsPoll. It passes device faults on to the DMA
 * manager, and blocks the devices behind a unit that has failed. See
 * docs/iommu-patch-4b.md (B7).
 */

#ifndef __DMA_IOMMU_FAULTS_H__
#define __DMA_IOMMU_FAULTS_H__

#include <os/osdefs.h>

// Time the worker sleeps between two rounds. A device fault is only reported,
// so a delay up to this long changes nothing for the system. The unit keeps
// the records in its own queue in the meantime.
#define DMA_IOMMU_FAULT_POLL_PERIOD_NS (100LL * NSEC_PER_MSEC)

// Number of fault records the worker reads from a unit with one call to
// DMAIOMMUBootUnitsPoll. A call that fills all of them is followed by another
// call to the same unit in the same round.
#define DMA_IOMMU_FAULT_BATCH 16U

/**
 * @brief Creates the iommu-faults kernel thread.
 *
 * Call once from thread context, after the IOMMU units were started. The
 * thread runs forever. It sleeps for DMA_IOMMU_FAULT_POLL_PERIOD_NS and then
 * runs DMAIOMMUFaultWorkerRound, again and again.
 *
 * @return OS_EOK when the thread was created. OS_EBUSY if the worker was
 *         already started, and no second thread is created. An error from
 *         ThreadCreate if the thread could not be created. A later call may
 *         then try again.
 */
KERNELABI oserr_t KERNELAPI
DMAIOMMUFaultWorkerStart(void);

/**
 * @brief Runs one round of the fault worker over unit indexes 0 to DMA_IOMMU_MAX_UNITS - 1.
 *
 * Call only from the iommu-faults thread, with no lock held. The worker keeps
 * its per-unit state without a lock, so two rounds must never run at the same
 * time. For each unit that the worker still polls:
 * - DMAIOMMUBootUnitsPoll reads up to DMA_IOMMU_FAULT_BATCH records. An index
 *   without a started unit is skipped without a log line.
 * - A DMAIOMMUFaultNoRoute record belongs to no domain. The worker counts it
 *   for the unit and logs it only when the count is a power of two (1, 2, 4,
 *   8 and so on). It is never passed to DMAManagerReportFault.
 * - Every other record goes to DMAManagerReportFault when the DMA manager is
 *   live. Before that, it is counted in a second counter of the unit, logged
 *   by the same power-of-two rule and dropped.
 * - The unit is polled again while a call fills the whole buffer. There is
 *   no limit on the number of calls.
 * - When the unit has failed, its records are handled first. Then the failure
 *   is logged once, DMARecoveryBlockFailedUnits stops the devices behind the
 *   unit if a DMA manager is live, and the unit is never polled again.
 * - Any other status of DMAIOMMUBootUnitsPoll is logged once, and the unit is
 *   never polled again.
 */
KERNELABI void KERNELAPI
DMAIOMMUFaultWorkerRound(void);

#endif //!__DMA_IOMMU_FAULTS_H__
