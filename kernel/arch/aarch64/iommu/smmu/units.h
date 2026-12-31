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
 * describes, decides which of them may be started, and adds those to the
 * shared boot unit list (memory/dma/iommu/boot-units.h), which starts them.
 * Answers the route questions of dma/iommu.h from the decoded IORT and the
 * unit states in that list.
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
 * Such a unit is added to the shared boot unit list, where it waits until
 * DMAIOMMUBootUnitsStart starts it. A debug line ties its register address to
 * the index the list gave it. Every other unit is logged and left as
 * firmware set it up. The decoded IORT is kept for the whole boot.
 *
 * @return OS_EOK when the IORT was decoded, also when no unit may be started.
 *         OS_ENOENT when firmware has no IORT. OS_EBUSY if discovery already
 *         succeeded. Another error if the IORT could not be read or decoded.
 *         No unit is added after a failure.
 */
KERNELABI oserr_t KERNELAPI
ArmSMMUUnitsDiscover(void);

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
 * - at least one of its mappings without an error leads to a unit that
 *   waits to be started or has started.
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
 * Never blocks. Call DMAIOMMUStartWait first, or a unit that is still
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
 * @brief Tells whether a named component may use direct DMA through the
 * MMU-500 units its IORT mappings lead to, units that Vali does not start.
 *
 * Every unit the device maps stream IDs to must be an MMU-500 that is not
 * started, and every one of those stream IDs must pass it untranslated
 * (mmu500/fwstate.h has the rule). A unit is read at most once per
 * boot, at the first question that needs it, and its state is kept, also
 * when it can't be used. The units are checked in the order of the IORT, and
 * the first stream that fails ends the check. May block: the questions are
 * serialized, and a unit is read inside the first one.
 *
 * Every answer is logged: one line per unit that passes, or one line that
 * names the stream and the reason that fails. The first read of a unit is
 * logged before its first register read and after its last.
 *
 * @param path Absolute ACPI path of the device, NUL terminated.
 * @return OS_EOK when every stream passes untranslated. OS_EINVALPARAMS for a
 *         NULL path. OS_EOOM when there was no memory to keep a unit's state.
 *         OS_ENOTSUPPORTED otherwise.
 */
KERNELABI oserr_t KERNELAPI
ArmSMMUUnitsCheckNamedComponent(
    _In_ const char* path);

/**
 * @brief Determines the DMA route flags (direct or translated) for a named
 * ACPI component that maps to at least one SMMU in the IORT.
 *
 * When the device maps to exactly one unit that is waiting or started in the
 * boot unit list, sets *flagsOut to ACPI_PCI_DMA_TRANSLATED. When that unit
 * failed to start, returns OS_ENOTSUPPORTED. When no mapped unit is started by
 * Vali, falls back to the read-only D20 MMU-500 check and sets *flagsOut to
 * ACPI_PCI_DMA_DIRECT if all streams pass untranslated.
 *
 * @param path     Normalized, NUL-terminated ACPI path.
 * @param flagsOut Receives ACPI_PCI_DMA_DIRECT or ACPI_PCI_DMA_TRANSLATED.
 * @return OS_EOK on success, OS_EINVALPARAMS for NULL inputs, OS_ENOENT if no
 *         SMMU mapping matches path, or OS_ENOTSUPPORTED / OS_EOOM on refusal.
 */
KERNELABI oserr_t KERNELAPI
ArmSMMUUnitsGetNamedComponentRoute(
    _In_  const char* path,
    _Out_ uint32_t*   flagsOut);

/**
 * @brief Resolves a named ACPI component to its started SMMU unit and stream IDs.
 *
 * Never blocks. Call DMAIOMMUStartWait first.
 *
 * @param path            Normalized, NUL-terminated ACPI path.
 * @param unitOut         Receives the started DMAIOMMUUnit_t backend.
 * @param hardwareIDs     Output buffer for the device's stream IDs.
 * @param capacity        Maximum entries hardwareIDs can hold.
 * @param countOut        Receives the number of stream IDs written.
 * @param cachePolicyOut  Receives the device cache policy from the IORT.
 * @param addressLimitOut Receives the lower of the route and unit address limits.
 * @return OS_EOK on success, OS_EINVALPARAMS for invalid inputs, OS_ENOENT if
 *         no SMMU translates path, or OS_ENOTSUPPORTED if unstarted, split
 *         across multiple units, or exceeding capacity.
 */
KERNELABI oserr_t KERNELAPI
ArmSMMUUnitsResolveAcpiDevice(
    _In_  const char*                path,
    _Out_ DMAIOMMUUnit_t**           unitOut,
    _Out_ uint32_t*                  hardwareIDs,
    _In_  uint32_t                   capacity,
    _Out_ uint32_t*                  countOut,
    _Out_ enum SHMDeviceCachePolicy* cachePolicyOut,
    _Out_ uint64_t*                  addressLimitOut);

#endif //!__ARM_SMMU_UNITS_H__
