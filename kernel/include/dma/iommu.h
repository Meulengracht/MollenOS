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
 * IOMMU units at boot. Each architecture finds the units that firmware
 * describes and adds the ones that are safe to start to the shared boot unit
 * list, which starts them and polls them for
 * faults. The architecture then tells the DMA layer which started unit
 * translates the DMA of a PCI function.
 */

#ifndef __DMA_IOMMU_H__
#define __DMA_IOMMU_H__

#include <os/osdefs.h>
#include <os/types/dma.h>
#include <os/types/dma_attachment.h>
#include <os/types/firmware.h>

// Private to the DMA layer, see <dma/iommu/backend.h>.
DECL_STRUCT(DMAIOMMUUnit);
DECL_STRUCT(DMAIOMMUFault);
DECL_STRUCT(DMAIOMMUReservedRange);

// The highest number of IOMMU units that the shared boot unit list holds.
// The fault worker keeps one record for each index.
#define DMA_IOMMU_MAX_UNITS 8U

// How long DMAIOMMUStartWait waits for unit start, counted from the call to
// DMAIOMMUStartBegin. Every hardware wait in unit start has its own 100 ms
// limit, so running out of this time points to a kernel fault in unit start.
#define DMA_IOMMU_START_TIMEOUT_NS (10ULL * NSEC_PER_SEC)

// Most reserved memory ranges that one requester can have.
#define DMA_IOMMU_MAX_FIRMWARE_RANGES 8U

/**
 * @brief The started IOMMU unit that translates the DMA of one requester.
 *
 * Unit stays valid until shutdown, because a started unit is never destroyed.
 * HardwareID is the ID that the unit sees on the requester's DMA traffic. On
 * Arm it is the stream ID that the IORT maps the PCI requester ID to, or zero
 * on a BCM2712 unit. AddressBase is the lowest device address (inclusive) in
 * the unit's translated window: zero when the window starts at device address
 * zero, or a granule-aligned bus offset (for example 0x10_0000_0000 for BCM2712
 * iommu5). AddressLimit is the highest device address (inclusive) that both
 * the unit and the firmware route accept. CachePolicy tells whether CPU cache
 * maintenance is needed around DMA.
 */
typedef struct DMAIOMMURoute {
    DMAIOMMUUnit_t*           Unit;
    uint32_t                  HardwareID;
    uint64_t                  AddressBase;
    uint64_t                  AddressLimit;
    enum SHMDeviceCachePolicy CachePolicy;
} DMAIOMMURoute_t;

/**
 * @brief Begins the boot-time start of the units in the boot unit list.
 *
 * Call once on the boot core, right before the bootstrapper is spawned. When
 * at least one unit waits, this begins the shared start state and creates the
 * iommu kernel thread, which starts the units beside early userspace.
 * Callers that need a started unit wait with DMAIOMMUStartWait. Does nothing
 * when no unit waits.
 *
 * The worker thread starts each waiting unit through its Start call and
 * records the result. It finishes the start state after every record is
 * written, and then polls the started units for faults on the same thread. If
 * no unit started, the thread exits. Failures are logged, the units involved
 * stay unstarted, and the boot always continues.
 */
KERNELAPI void KERNELABI
DMAIOMMUBootUnitsStart(void);

/**
 * @brief Turns translation off on the units in the boot unit list, right before
 * the machine powers off or resets.
 *
 * Firmware that runs after a reset does not expect a unit that still refuses
 * its DMA. Only the power system call may call this, after the other cores
 * were halted and the log went to panic mode. A halted core may hold any lock,
 * so this takes no lock, does not sleep and allocates nothing. From here on a
 * device address is used as a physical address, so the devices must have been
 * stopped before.
 *
 * Calls the Stop call of every unit that has one, whatever the state of the
 * unit. A unit whose start failed keeps its partial hardware state and may
 * translate, so the state in the list does not tell. The Stop call reads that
 * from the hardware. A failed Stop is logged with the index of the unit and
 * its status, and the other units are still stopped.
 */
KERNELAPI void KERNELABI
DMAIOMMUBootUnitsStop(void);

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
KERNELAPI oserr_t KERNELABI
DMAIOMMUStartWait(void);

#endif //!__DMA_IOMMU_H__
