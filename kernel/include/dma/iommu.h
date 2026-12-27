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
 * on a BCM2712 unit. AddressLimit is the highest device address (inclusive)
 * that both the unit and the firmware route accept. CachePolicy tells whether
 * CPU cache maintenance is needed around DMA.
 */
typedef struct DMAIOMMURoute {
    DMAIOMMUUnit_t*           Unit;
    uint32_t                  HardwareID;
    uint64_t                  AddressLimit;
    enum SHMDeviceCachePolicy CachePolicy;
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
KERNELAPI void KERNELABI
ArchIommuDiscover(void);

/**
 * @brief Finds the started IOMMU unit that translates the DMA of one PCI function.
 *
 * Never blocks. Call DMAIOMMUStartWait first, or a unit that is still
 * starting is reported as not started.
 *
 * The path of the requester (RootBus, PathLength and Path) names the bridges
 * above the function, from the root bus down. Firmware on some architectures
 * lists only a bridge, and the function behind it is found through its path.
 * A PathLength of 0 means that the caller does not know the path. Arm finds
 * the unit by segment and requester ID alone and ignores the path. An
 * architecture that needs the path answers OS_ENOTSUPPORTED without one.
 *
 * @param requester The PCI function. Kind must be DMA_REQUESTER_PCI. Segment is
 *                  its PCI segment group and Id its PCI requester ID.
 * @param routeOut  Receives the route on success. Unchanged on failure.
 * @return OS_EOK on success. OS_EINVALPARAMS if requester or routeOut is NULL.
 *         OS_ENOENT if no IOMMU translates for the function. OS_ENOTSUPPORTED
 *         if its unit was not started, its hardware ID is held by firmware,
 *         firmware gives it more than one hardware ID, its PCI root does not
 *         keep DMA coherent with the CPU caches, its path is needed but not
 *         known, or this build has no IOMMU support.
 */
KERNELAPI oserr_t KERNELABI
ArchIommuResolvePci(
    _In_  const OSDmaRequester_t* requester,
    _Out_ DMAIOMMURoute_t*        routeOut);

/**
 * @brief Finds the started IOMMU unit that translates a Device Tree node.
 *
 * Never blocks. Call DMAIOMMUStartWait first, or a unit that is still
 * starting is reported as not started.
 *
 * @param phandle  Valid Device Tree phandle of the consumer node.
 * @param routeOut Receives the route and cache policy on success.
 * @return OS_EOK on success, OS_EINVALPARAMS if phandle or routeOut is invalid,
 *         OS_ENOENT if no IOMMU translates the node, or OS_ENOTSUPPORTED if the
 *         unit is not started or Device Tree IOMMUs are not supported.
 */
KERNELAPI oserr_t KERNELABI
ArchIommuResolveDeviceTree(
    _In_  uint32_t         phandle,
    _Out_ DMAIOMMURoute_t* routeOut);

/**
 * @brief Lists the memory that firmware keeps in use through one requester.
 *
 * Firmware can keep using a device after boot, for example a USB controller
 * that it drives for the keyboard. The device then reads and writes memory that
 * firmware set aside for it, at physical addresses. Such memory must stay
 * reachable for the device, at the same address, when its IOMMU unit
 * translates. Domain creation asks for the ranges of every requester of a
 * domain and maps them before it connects the domain.
 *
 * Never blocks. Only firmware tables that were decoded at boot are read. The
 * ranges come from those tables, never from a caller of a system call. They
 * may come in any order and may overlap each other.
 *
 * @param requester The device, as in a domain request that was checked. Both
 *                  kinds of requester are accepted. Domain creation has
 *                  found a started unit for it.
 * @param ranges    Receives the ranges. First and Last are both part of a range.
 *                  They are physical addresses, First is the first byte of a
 *                  granule and Last is the last byte of a granule.
 * @param capacity  Number of entries in ranges. DMA_IOMMU_MAX_FIRMWARE_RANGES
 *                  is the most a requester can have.
 * @param countOut  Receives the number of ranges, 0 when firmware names no
 *                  memory for the requester. Unchanged on failure. The entries
 *                  of ranges are not valid then.
 * @return OS_EOK on success, also when there is no range or this build has no
 *         IOMMU support. OS_EINVALPARAMS if requester, ranges or countOut is
 *         NULL. OS_ENOTSUPPORTED if the requester has more than capacity
 *         ranges.
 */
KERNELAPI oserr_t KERNELABI
ArchIommuGetReservedMemory(
    _In_  const OSDmaRequester_t* requester,
    _Out_ DMAIOMMUReservedRange_t* ranges,
    _In_  uint32_t                capacity,
    _Out_ uint32_t*               countOut);

/**
 * @brief Tells what the firmware tables say about the DMA of one ACPI
 * namespace device that is not a PCI function, such as an IORT named
 * component. FirmwareDmaQuery calls it.
 *
 * Only tables and the state of the IOMMU units are read, never AML. On
 * AArch64 the device is looked up in the IORT. A named component whose
 * mappings lead to no SMMU gets direct DMA with the address limit and the
 * coherency of its IORT node. So does one whose mappings lead only to
 * MMU-500 units that Vali does not start, when firmware left every one of
 * its stream IDs untranslated there. Any other route through an SMMU gets
 * OS_ENOTSUPPORTED in Status, as translated DMA for named components is not
 * built. On x86 every device gets direct, coherent DMA without a limit. The
 * exception is a machine where firmware left an Intel VT-d unit translating
 * and that unit serves an ACPI namespace device. Every device then gets
 * OS_ENOTSUPPORTED in Status, because the kernel does not read which ACPI
 * path the unit serves.
 * May block on AArch64: the first question about a device behind such an
 * MMU-500 reads the unit's registers once, and questions wait for each
 * other.
 *
 * @param path     Absolute path with padded name segments ("\_SB_.USB3"),
 *                 as AcpiPathNormalize writes it. NUL terminated.
 * @param routeOut Receives the answer. Status is OS_EOK with a route, or
 *                 why there is none: OS_ENOENT when the tables do not name the
 *                 device, OS_ENOTSUPPORTED when the route can't be used.
 * @return OS_EOK when routeOut was written, OS_EINVALPARAMS when path or
 *         routeOut is NULL.
 */
KERNELAPI oserr_t KERNELABI
ArchIommuResolveAcpiDevice(
    _In_  const char*           path,
    _Out_ OSFirmwareDmaRoute_t* routeOut);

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
