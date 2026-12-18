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
 * IOMMU Hardware Wait Deadlines
 * Time limits for loops that poll IOMMU hardware. Any IOMMU backend can use
 * them. They only read the system timer.
 */

#ifndef __DMA_IOMMU_DEADLINE_H__
#define __DMA_IOMMU_DEADLINE_H__

#include <os/osdefs.h>

// The longest single hardware wait, 100 ms (in nanoseconds). A stalled
// controller then fails promptly instead of hanging a kernel thread.
// DMAIOMMUDeadlineBegin refuses longer waits.
#define DMA_IOMMU_WAIT_MAX_NS 100000000ULL

/**
 * @brief Tracks how long a polling loop has been waiting for IOMMU hardware.
 *
 * Uses system timer timestamps instead of a loop counter, so a wait lasts the
 * same real time regardless of CPU speed. Initialize this with
 * DMAIOMMUDeadlineBegin.
 */
typedef struct DMAIOMMUDeadline {
    uint64_t Start;  // System timer timestamp (in nanoseconds) when waiting started.
    uint64_t Budget; // Maximum wait duration in nanoseconds.
} DMAIOMMUDeadline_t;

/**
 * @brief Starts a hardware wait timer after the caller holds the unit mutex.
 *
 * Call this after acquiring the unit mutex, so time spent waiting for another
 * CPU to drop the lock does not count against the hardware timeout. Requires
 * a running system timer, so polling cannot spin forever on a clock that does
 * not advance.
 *
 * @param timeoutNs   Maximum wait duration in nanoseconds (1 to DMA_IOMMU_WAIT_MAX_NS).
 * @param deadlineOut Receives the initialized deadline on success.
 * @return OS_EOK on success, OS_EINVALPARAMS if deadlineOut is NULL or
 *         timeoutNs is out of range, or OS_ENOTSUPPORTED when the system
 *         timer is not running yet.
 */
KERNELABI oserr_t KERNELAPI
DMAIOMMUDeadlineBegin(
    _In_  uint64_t            timeoutNs,
    _Out_ DMAIOMMUDeadline_t* deadlineOut);

/**
 * @brief Checks whether the wait duration has elapsed.
 *
 * @param deadline Deadline previously initialized by DMAIOMMUDeadlineBegin.
 * @return true if the elapsed time has reached or passed Budget, false otherwise.
 */
KERNELABI bool KERNELAPI
DMAIOMMUDeadlineExpired(
    _In_ const DMAIOMMUDeadline_t* deadline);

#endif //!__DMA_IOMMU_DEADLINE_H__
