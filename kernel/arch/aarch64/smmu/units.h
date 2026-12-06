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
 * Arm SMMU units in normal boots. Finds the SMMU units that the ACPI IORT
 * describes, decides which of them may be started, and keeps them for the
 * whole boot. See docs/iommu-patch-4b.md (B2 and B3).
 */

#ifndef __ARM_SMMU_UNITS_H__
#define __ARM_SMMU_UNITS_H__

#include <os/osdefs.h>
#include <dma/iommu.h>

/**
 * @brief Decodes the ACPI IORT once and probes every SMMU unit that may be started.
 *
 * Runs on the boot core, before the ACPI device scan. A unit may be started
 * when all of these hold:
 * - It is an SMMUv3 unit.
 * - At least one IORT mapping leads to it, and every mapping that does comes
 *   from a PCI root complex node.
 * - Firmware holds none of its stream IDs (IORT RMR node).
 * - SMMUv3UnitCreate accepts it. Create maps the registers and reads the ID
 *   registers, but writes no register and gives the unit no memory to read.
 *
 * Such a unit is kept as pending until it is started. Every other unit is
 * logged and left as firmware set it up. The decoded IORT is kept for the
 * whole boot.
 *
 * @return OS_EOK when the IORT was decoded, also when no unit may be started.
 *         OS_ENOENT when firmware has no IORT. OS_EBUSY if discovery already
 *         succeeded. Another error if the IORT could not be read or decoded.
 *         No unit is pending after a failure.
 */
KERNELABI oserr_t KERNELAPI
ArmSMMUUnitsDiscover(void);

/**
 * @brief Tells whether at least one probed unit waits to be started.
 *
 * Call on the boot core before ArmSMMUUnitsStart runs.
 *
 * @return true when ArmSMMUUnitsDiscover left at least one unit pending.
 */
KERNELABI bool KERNELAPI
ArmSMMUUnitsPending(void);

/**
 * @brief Starts every pending unit with SMMUv3UnitStart.
 *
 * Call once, in thread context, after ArmSMMUUnitsDiscover. Each unit is
 * recorded as started or as failed. A unit that fails to start is logged and
 * keeps its partial hardware state until shutdown, and the devices behind it
 * get no DMA. The records are written before this returns. Other threads may
 * read them once DMAIOMMUStartFinish has been called and they have seen that
 * in DMAIOMMUStartWait.
 */
KERNELABI void KERNELAPI
ArmSMMUUnitsStart(void);

/**
 * @brief Tells whether the PCI root of a segment sends DMA through an SMMU unit that will be started.
 *
 * Used for the DMA answer of a PCI root (ACPI_PCI_DMA_TRANSLATED) during the
 * ACPI device scan, before the units are started. The answer is for the whole
 * root. ArmSMMUUnitsResolvePci decides later for each function. The root is
 * accepted when:
 * - the IORT has exactly one PCI root node for the segment,
 * - its decoded route has no error and keeps device DMA coherent with the CPU
 *   caches, and
 * - at least one of its mappings without an error leads to a unit that is
 *   pending or started.
 *
 * @param segment         PCI segment group of the root.
 * @param addressLimitOut Receives the address limit of the root from the IORT.
 *                        Unchanged on failure.
 * @return OS_EOK when the root is accepted. OS_EINVALPARAMS if addressLimitOut
 *         is NULL. OS_ENOENT if no IORT was decoded or it has no PCI root node
 *         for the segment. OS_ENOTSUPPORTED if the root is refused.
 */
KERNELABI oserr_t KERNELAPI
ArmSMMUUnitsGetTranslatedPciLimit(
    _In_  uint32_t  segment,
    _Out_ uint64_t* addressLimitOut);

/**
 * @brief Finds the started SMMU unit that translates the DMA of one PCI function.
 *
 * Never blocks. Call ArchIommuWaitStarted first, or a unit that is still
 * starting is reported as not started. The route uses the decoded IORT: the
 * PCI root that covers the function maps its requester ID to a stream ID on
 * one unit. The route is refused when:
 * - the IORT gives the function more than one stream ID,
 * - the PCI root does not keep device DMA coherent with the CPU caches,
 * - firmware holds the stream ID (IORT RMR), or
 * - the unit was not started.
 *
 * @param segment     PCI segment group of the function.
 * @param requesterId PCI requester ID: bus in bits 15:8, device and function
 *                    in bits 7:0.
 * @param routeOut    Receives the route on success. Unchanged on failure.
 * @return OS_EOK on success. OS_EINVALPARAMS if routeOut is NULL. OS_ENOENT
 *         if no SMMU translates for the function, also when no IORT was
 *         decoded. OS_ENOTSUPPORTED or another error from the IORT lookup if
 *         the route is refused.
 */
KERNELABI oserr_t KERNELAPI
ArmSMMUUnitsResolvePci(
    _In_  uint32_t         segment,
    _In_  uint16_t         requesterId,
    _Out_ DMAIOMMURoute_t* routeOut);

/**
 * @brief Tells whether at least one unit was started.
 *
 * Call after ArmSMMUUnitsStart has returned, on the thread that called it or
 * after DMAIOMMUStartWait has seen that start finished.
 *
 * @return true when at least one unit is recorded as started.
 */
KERNELABI bool KERNELAPI
ArmSMMUUnitsAnyStarted(void);

/**
 * @brief Reads the fault records of the started unit at one index with SMMUv3UnitPoll.
 *
 * The index is the unit's index in the discovery table, the same index the
 * IORT mappings use. Call from thread context with no lock held.
 *
 * @param index    Index of the unit in the discovery table.
 * @param unitOut  Receives the generic unit of the SMMUv3 unit. Set for every
 *                 status except OS_ENOENT and OS_EINVALPARAMS.
 * @param faults   Receives up to capacity fault records.
 * @param capacity Number of records faults can hold. Must be at least 1.
 * @param countOut Receives the number of records written.
 * @return OS_EINVALPARAMS if an output is NULL or capacity is 0. OS_ENOENT,
 *         with *countOut set to 0, when no IORT was decoded, the index is past
 *         the unit list, or the unit is not recorded as started. Otherwise the
 *         status of SMMUv3UnitPoll, unchanged: OS_EOK while the unit is
 *         healthy and OS_ECANCELLED once it has failed. Records written in the
 *         same call stay valid with every status of SMMUv3UnitPoll.
 */
KERNELABI oserr_t KERNELAPI
ArmSMMUUnitsPoll(
    _In_  uint32_t              index,
    _Out_ struct DMAIOMMUUnit** unitOut,
    _Out_ struct DMAIOMMUFault* faults,
    _In_  uint32_t              capacity,
    _Out_ uint32_t*             countOut);

#endif //!__ARM_SMMU_UNITS_H__
