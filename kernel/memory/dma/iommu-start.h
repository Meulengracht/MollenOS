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
 * Boot-time start of IOMMU units, shared by every architecture. The boot
 * unit list (iommu/boot-units.c) calls DMAIOMMUStartBegin before it hands
 * unit start to a kernel thread. That thread calls DMAIOMMUStartFinish once
 * every unit has been handled. Callers that need a started unit wait in
 * DMAIOMMUStartWait.
 * See docs/iommu-patch-4b.md (B2, "The wait").
 */

#ifndef __DMA_IOMMU_START_H__
#define __DMA_IOMMU_START_H__

#include <os/osdefs.h>

// How long DMAIOMMUStartWait waits for unit start, counted from the call to
// DMAIOMMUStartBegin. Every hardware wait in unit start has its own 100 ms
// limit, so running out of this time points to a kernel fault in unit start.
#define DMA_IOMMU_START_TIMEOUT_NS (10ULL * NSEC_PER_SEC)

/**
 * @brief Records that unit start has begun and fixes the shared deadline.
 *
 * Call once on the boot core, before the thread that starts the units is
 * created and before any caller can reach DMAIOMMUStartWait. The deadline is
 * DMA_IOMMU_START_TIMEOUT_NS after this call, in monotonic system time.
 *
 * @return OS_EOK on success. OS_ENOTSUPPORTED if the system clock is not
 *         running yet. OS_EBUSY if unit start has already begun. Nothing
 *         changes on failure, and waiters keep returning OS_EOK at once.
 */
KERNELABI oserr_t KERNELAPI
DMAIOMMUStartBegin(void);

/**
 * @brief Records that unit start has finished and wakes every waiter.
 *
 * Call once after DMAIOMMUStartBegin, from the start thread when it has
 * handled every unit, or from the boot core when that thread could not be
 * created. Units that did not start stay unstarted.
 *
 * @return OS_EOK on success. OS_EBUSY if unit start was not running. An error
 *         from FutexWake if waking failed. Start counts as finished even then,
 *         and a waiter that was not woken sees it when its sleep ends.
 */
KERNELABI oserr_t KERNELAPI
DMAIOMMUStartFinish(void);

/**
 * @brief Waits until unit start has finished or the shared deadline has passed.
 *
 * Call from thread context, with no spinlock held. Every caller uses the same
 * deadline, so a unit start that hangs delays the system once and not once
 * per caller. A start that finishes after the deadline still counts. Later
 * calls then return OS_EOK.
 *
 * @return OS_EOK if no unit start was begun or start has finished.
 *         OS_ETIMEOUT if start was still running when the deadline passed.
 *         An error from FutexWait if waiting failed.
 */
KERNELABI oserr_t KERNELAPI
DMAIOMMUStartWait(void);

#endif //!__DMA_IOMMU_START_H__
