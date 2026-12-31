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
 * Architecture IOMMU Interface
 * - Boot-time IOMMU discovery, requester routing, and firmware reserved memory
 *   ranges implemented by each architecture.
 */

#ifndef __VALI_ARCH_IOMMU_H__
#define __VALI_ARCH_IOMMU_H__

#include <os/osdefs.h>
#include <os/types/dma.h>
#include <os/types/dma_attachment.h>
#include <os/types/firmware.h>

DECL_STRUCT(DMAIOMMURoute);
DECL_STRUCT(DMAIOMMUReservedRange);
DECL_STRUCT(DMAIOMMUUnit);

/**
 * @brief Finds IOMMU units described by firmware and checks which may be started.
 *
 * Runs once on the boot core before the ACPI device scan. Writes no unit
 * registers and starts no units. Adds safe units with DMAIOMMUBootUnitsAdd so
 * DMAIOMMUBootUnitsStart can start them later. Logs problems and continues boot.
 * Does nothing on architectures without IOMMU support.
 */
KERNELAPI void KERNELABI
ArchIommuDiscover(void);

/**
 * @brief Finds the started IOMMU unit that translates DMA for a PCI function.
 *
 * Never blocks. Call DMAIOMMUStartWait first, or a unit still starting is
 * reported as not started.
 *
 * @param requester PCI requester (Kind must be DMA_REQUESTER_PCI).
 * @param routeOut  Receives the route on success. Unchanged on failure.
 * @return OS_EOK on success, OS_EINVALPARAMS for NULL arguments, OS_ENOENT when
 *         no IOMMU translates for the function, or OS_ENOTSUPPORTED when the
 *         unit is unstarted, its path is missing, its ID is held by firmware,
 *         or this build has no IOMMU support.
 */
KERNELAPI oserr_t KERNELABI
ArchIommuResolvePci(
    _In_  const OSDmaRequester_t* requester,
    _Out_ DMAIOMMURoute_t*        routeOut);

/**
 * @brief Finds the started IOMMU unit that translates a Device Tree node.
 *
 * Never blocks. Call DMAIOMMUStartWait first.
 *
 * @param phandle  Valid Device Tree phandle of the consumer node.
 * @param routeOut Receives the route and cache policy on success.
 * @return OS_EOK on success, OS_EINVALPARAMS for invalid inputs, OS_ENOENT when
 *         no IOMMU translates the node, or OS_ENOTSUPPORTED when unstarted or
 *         Device Tree IOMMUs are unsupported.
 */
KERNELAPI oserr_t KERNELABI
ArchIommuResolveDeviceTree(
    _In_  uint32_t         phandle,
    _Out_ DMAIOMMURoute_t* routeOut);

/**
 * @brief Lists memory ranges kept in use by firmware for one requester.
 *
 * Never blocks. Reads only firmware tables decoded at boot. Ranges may be
 * unordered and overlapping.
 *
 * @param requester Requester whose started IOMMU unit has been resolved.
 * @param ranges    Output buffer for inclusive physical ranges.
 * @param capacity  Entry capacity of ranges (at most DMA_IOMMU_MAX_FIRMWARE_RANGES).
 * @param countOut  Receives the count (0 if none). Unchanged on failure.
 * @return OS_EOK on success, OS_EINVALPARAMS for NULL arguments, or
 *         OS_ENOTSUPPORTED if the requester exceeds capacity.
 */
KERNELAPI oserr_t KERNELABI
ArchIommuGetReservedMemory(
    _In_  const OSDmaRequester_t*  requester,
    _Out_ DMAIOMMUReservedRange_t* ranges,
    _In_  uint32_t                 capacity,
    _Out_ uint32_t*                countOut);

/**
 * @brief Reports what firmware tables say about DMA for a non-PCI ACPI
 * namespace device such as an IORT named component. Called by FirmwareDmaQuery.
 *
 * Reads only firmware tables and IOMMU unit state, never AML. May block on
 * AArch64 when first reading an MMU-500 unit's registers.
 *
 * @param path     Normalized, NUL-terminated ACPI path ("\_SB_.USB3").
 * @param routeOut Receives the answer. Status holds OS_EOK, OS_ENOENT, or
 *                 OS_ENOTSUPPORTED.
 * @return OS_EOK when routeOut was written, or OS_EINVALPARAMS for NULL inputs.
 */
KERNELAPI oserr_t KERNELABI
ArchIommuResolveAcpiDevice(
    _In_  const char*           path,
    _Out_ OSFirmwareDmaRoute_t* routeOut);

/**
 * @brief Finds the started IOMMU unit and hardware IDs for a named ACPI device.
 *
 * Never blocks. Call DMAIOMMUStartWait first.
 *
 * @param path            Normalized, NUL-terminated ACPI path ("\_SB_.USB3").
 * @param unitOut         Receives the started IOMMU backend unit on success.
 * @param hardwareIDs     Output buffer for the device's stream/hardware IDs.
 * @param capacity        Maximum entries hardwareIDs can hold.
 * @param countOut        Receives the number of hardware IDs written.
 * @param addressLimitOut Receives the inclusive address limit of the route.
 * @param cachePolicyOut  Receives the device cache coherency policy.
 * @return OS_EOK on success, OS_EINVALPARAMS for invalid inputs, OS_ENOENT when
 *         no IOMMU translates the device, or OS_ENOTSUPPORTED when unstarted,
 *         unsupported, or the ID list exceeds capacity.
 */
KERNELAPI oserr_t KERNELABI
ArchIommuResolveAcpiDomain(
    _In_  const char*                path,
    _Out_ DMAIOMMUUnit_t**           unitOut,
    _Out_ uint32_t*                  hardwareIDs,
    _In_  uint32_t                   capacity,
    _Out_ uint32_t*                  countOut,
    _Out_ enum SHMDeviceCachePolicy* cachePolicyOut,
    _Out_ uint64_t*                  addressLimitOut);

#endif //!__VALI_ARCH_IOMMU_H__
