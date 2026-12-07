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
#include <os/types/firmware.h>
#include <os/types/pci_window.h>

// Private to the DMA layer, see memory/dma/backend.h.
struct DMAIOMMUUnit;
struct DMAIOMMUFault;

// The highest number of IOMMU units that the shared boot unit list holds.
// The fault worker keeps one record for each index.
#define DMA_IOMMU_MAX_UNITS 8U

/**
 * @brief The started IOMMU unit that translates the DMA of one PCI function.
 *
 * Unit stays valid until shutdown, because a started unit is never destroyed.
 * HardwareID is the ID that the unit sees on the function's DMA requests. On
 * Arm it is the stream ID that the IORT maps the PCI requester ID to. Where
 * the unit sees the PCI requester ID itself, it is that ID.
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
 * Each unit that may be started is added with DMAIOMMUBootUnitsAdd, and
 * DMAIOMMUBootUnitsStart starts it later. Problems are logged and leave the
 * affected units unstarted, so the boot always continues. An architecture
 * without IOMMU support does nothing.
 */
KERNELABI void KERNELAPI
ArchIommuDiscover(void);

/**
 * @brief Finds the started IOMMU unit that translates the DMA of one PCI function.
 *
 * Never blocks. Call DMAIOMMUStartWait (memory/dma/iommu-start.h) first, or
 * a unit that is still starting is reported as not started.
 *
 * @param segment     PCI segment group of the function.
 * @param requesterId PCI requester ID of the function: the bus number in bits
 *                    15:8, the device number in bits 7:3 and the function
 *                    number in bits 2:0.
 * @param routeOut    Receives the route on success. Unchanged on failure.
 * @return OS_EOK on success. OS_EINVALPARAMS if routeOut is NULL. OS_ENOENT if
 *         no IOMMU translates for the function. OS_ENOTSUPPORTED if its unit
 *         was not started, its hardware ID is held by firmware, firmware
 *         gives it more than one hardware ID, its PCI root does not keep DMA
 *         coherent with the CPU caches, or this build has no IOMMU support.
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
 * ranges out of use. Port I/O windows are left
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
 * @brief Tells what the firmware tables say about the DMA of one ACPI
 * namespace device that is not a PCI function, such as an IORT named
 * component. FirmwareDmaQuery calls it.
 *
 * Only tables and the state of the IOMMU units are read, never AML. On
 * AArch64 the device is looked up in the IORT. A named component whose
 * mappings lead to no SMMU gets direct DMA with the address limit and the
 * coherency of its IORT node. One whose DMA passes an SMMU gets
 * OS_ENOTSUPPORTED in Status, as translated DMA for named components is not
 * built. On x86 every device gets direct, coherent DMA without a limit.
 * Never blocks.
 *
 * @param path     Absolute path with padded name segments ("\_SB_.USB3"),
 *                 as AcpiPathNormalize writes it. NUL terminated.
 * @param routeOut Receives the answer. Status is OS_EOK with a route, or
 *                 why there is none: OS_ENOENT when the tables do not name the
 *                 device, OS_ENOTSUPPORTED when the route can't be used.
 * @return OS_EOK when routeOut was written, OS_EINVALPARAMS when path or
 *         routeOut is NULL.
 */
KERNELABI oserr_t KERNELAPI
ArchIommuResolveAcpiDevice(
    _In_  const char*           path,
    _Out_ OSFirmwareDmaRoute_t* routeOut);

#endif //!__DMA_IOMMU_H__
