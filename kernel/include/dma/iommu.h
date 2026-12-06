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
 * describes, starts the ones that are safe to start, and tells the DMA layer
 * which started unit translates the DMA of a PCI function. The fault worker
 * reads the fault records of each started unit through it. The design is
 * described in docs/iommu-patch-4b.md (B2, B3 and B7).
 */

#ifndef __DMA_IOMMU_H__
#define __DMA_IOMMU_H__

#include <os/osdefs.h>
#include <os/types/pci_window.h>

// Private to the DMA layer, see memory/dma/backend.h.
struct DMAIOMMUUnit;
struct DMAIOMMUFault;

// The highest number of IOMMU units that any architecture reports through
// ArchIommuPollUnit. The fault worker keeps one record for each index.
#define DMA_IOMMU_MAX_UNITS 8U

/**
 * @brief The started IOMMU unit that translates the DMA of one PCI function.
 *
 * Unit stays valid until shutdown, because a started unit is never destroyed.
 * HardwareID is the ID that the unit sees on the function's DMA requests. On
 * Arm it is the stream ID that the IORT maps the PCI requester ID to.
 * AddressLimit is the highest device address (inclusive) that both the unit
 * and the firmware route accept for this function.
 */
typedef struct DMAIOMMURoute {
    struct DMAIOMMUUnit* Unit;
    uint32_t             HardwareID;
    uint64_t             AddressLimit;
} DMAIOMMURoute_t;

/**
 * @brief Finds the IOMMU units that firmware describes and checks which may be started.
 *
 * Runs once on the boot core, right before the ACPI device scan. Each PCI root
 * gets its DMA answer during that scan, and the answer depends on which units
 * will be started, so this must run first. Firmware tables and unit ID
 * registers may be read. No unit register is written and no unit is started.
 * Problems are logged and leave the affected units unstarted, so the boot
 * always continues. An architecture without IOMMU support does nothing.
 */
KERNELABI void KERNELAPI
ArchIommuDiscover(void);

/**
 * @brief Begins the boot-time start of the IOMMU units that discovery accepted.
 *
 * Runs once on the boot core, right before the bootstrapper is spawned. When
 * at least one unit waits to be started, this fixes the shared start deadline
 * and creates a kernel thread that starts the units beside early userspace.
 * Callers that need a started unit wait with ArchIommuWaitStarted. Does
 * nothing when no unit waits. Failures are logged, the affected units stay
 * unstarted, and the boot always continues.
 */
KERNELABI void KERNELAPI
ArchIommuStart(void);

/**
 * @brief Waits until the boot-time start of IOMMU units has finished.
 *
 * Call from thread context. Every caller shares one deadline, 10 seconds after
 * unit start began, so a start that hangs delays the system once and not once
 * per caller.
 *
 * @return OS_EOK at once if no unit had to be started or start has finished.
 *         OS_ETIMEOUT if start was still running when the shared deadline
 *         passed.
 */
KERNELABI oserr_t KERNELAPI
ArchIommuWaitStarted(void);

/**
 * @brief Finds the started IOMMU unit that translates the DMA of one PCI function.
 *
 * Never blocks. Call ArchIommuWaitStarted first, or a unit that is still
 * starting is reported as not started.
 *
 * @param segment     PCI segment group of the function.
 * @param requesterId PCI requester ID of the function: the bus number in bits
 *                    15:8, the device number in bits 7:3 and the function
 *                    number in bits 2:0.
 * @param routeOut    Receives the route on success. Unchanged on failure.
 * @return OS_EOK on success. OS_EINVALPARAMS if routeOut is NULL. OS_ENOENT if
 *         no IOMMU translates for the function. OS_ENOTSUPPORTED if its unit
 *         was not started, its stream ID is held by firmware, firmware gives
 *         it more than one stream ID, its PCI root does not keep DMA coherent
 *         with the CPU caches, or this build has no IOMMU support.
 */
KERNELABI oserr_t KERNELAPI
ArchIommuResolvePci(
    _In_  uint32_t         segment,
    _In_  uint16_t         requesterId,
    _Out_ DMAIOMMURoute_t* routeOut);

/**
 * @brief Copies the memory windows of the PCI root that covers one bus.
 *
 * A device address inside a memory window can be taken by another device on
 * the bus and never reach the IOMMU, so a translated domain keeps these
 * ranges out of use (docs/iommu-patch-4b.md, B5). Port I/O windows are left
 * out. Never blocks.
 *
 * @param segment  PCI segment group of the bus.
 * @param bus      Bus number.
 * @param windows  Receives the windows, with bus and CPU addresses.
 * @param capacity Number of entries that windows can hold.
 * @param countOut Receives the number of windows written. It can be 0.
 * @return OS_EOK on success. OS_EINVALPARAMS if windows or countOut is NULL.
 *         OS_ENOENT if no root covers the bus. OS_ENOTSUPPORTED if the root
 *         has more windows than capacity, or if this build has no IOMMU
 *         support. Nothing is written on failure.
 */
KERNELABI oserr_t KERNELAPI
ArchIommuGetPciWindows(
    _In_  uint32_t                 segment,
    _In_  uint8_t                  bus,
    _Out_ struct PciAddressWindow* windows,
    _In_  uint32_t                 capacity,
    _Out_ uint32_t*                countOut);

/**
 * @brief Reads the fault records of the started IOMMU unit at one index.
 *
 * Polls the unit once. The fault worker calls this for every index from 0 to
 * DMA_IOMMU_MAX_UNITS - 1 (docs/iommu-patch-4b.md, B7). Call from thread
 * context with no lock held. The unit takes its own lock.
 *
 * A unit writes one record for each device access it refused, and one
 * DMAIOMMUFaultReportsLost record when it had to drop records. When the call
 * returns capacity records, more may be waiting, and the caller should poll
 * again.
 *
 * @param index    Index of the unit, from 0 to DMA_IOMMU_MAX_UNITS - 1.
 * @param unitOut  Receives the generic unit, the one DMAManagerReportFault
 *                 takes. Set for every status except OS_ENOENT and
 *                 OS_EINVALPARAMS.
 * @param faults   Receives up to capacity fault records.
 * @param capacity Number of records faults can hold. Must be at least 1.
 * @param countOut Receives the number of records written.
 * @return OS_EOK while the unit is healthy, also when records were written.
 *         OS_ENOENT when no started unit has this index: the index is past
 *         the list, or the unit was skipped, is still waiting to be started
 *         or failed to start. *countOut is 0 then. OS_ECANCELLED once the
 *         unit has failed. Records written in the same call are still valid.
 *         OS_EINVALPARAMS if an output is NULL or capacity is 0. Another
 *         error from the unit's own poll routine is passed on unchanged.
 */
KERNELABI oserr_t KERNELAPI
ArchIommuPollUnit(
    _In_  uint32_t              index,
    _Out_ struct DMAIOMMUUnit** unitOut,
    _Out_ struct DMAIOMMUFault* faults,
    _In_  uint32_t              capacity,
    _Out_ uint32_t*             countOut);

#endif //!__DMA_IOMMU_H__
