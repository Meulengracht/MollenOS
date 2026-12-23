/**
 * Copyright 2026, Philip Meulengracht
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
 * x86 IOMMU units in normal boots (docs/iommu-patch-5c.md, E2 to E6 and E8).
 * Finds the VT-d units that the ACPI DMAR table describes, decides which of
 * them may be started, and adds those to the shared boot unit list
 * (dma/iommu/boot-units.h), which starts them. Answers the route questions of
 * dma/iommu.h and arch/acpi.h from the decoded table and the unit states in
 * that list.
 *
 * Built for AMD64 only (docs/iommu-patch-5a.md, C6). The hooks in
 * components/iommu.c and components/acpi-pci.c call it in builds with
 * VALI_X86_IOMMU. Without that option nothing calls it.
 */

#ifndef __X86_IOMMU_UNITS_H__
#define __X86_IOMMU_UNITS_H__

#include <os/osdefs.h>
#include <dma/iommu.h>

/**
 * @brief Decodes the DMAR table once and creates every unit that may be started.
 *
 * Runs on the boot core before userspace, after the kernel has read the ACPI
 * tables. A unit may be started when all of these hold:
 * - Firmware left translation, the invalidation queue, interrupt remapping
 *   and the protected memory regions off.
 * - No reserved memory entry of the table names a device behind it. Such a
 *   device keeps using memory after boot, and nothing maps that memory.
 * - None of its device entries names an ACPI namespace device. Only the DMA of
 *   PCI functions is managed, so starting the unit would cut that device off.
 * - VTDUnitCreate accepts it. Create maps the registers and reads them, but
 *   writes no register and gives the unit no memory to read.
 *
 * A PCI segment is all or nothing. Its units are added to the shared boot unit
 * list only when every one of them may be started. There they wait until
 * DMAIOMMUBootUnitsStart starts them. Otherwise none is added, and the units
 * that were created are destroyed again without a register write.
 *
 * One line for each unit gives its register address, its segment and either
 * its index in the boot unit list or the rule that failed. One line for each
 * segment that is kept back names the unit and the rule that did it. The
 * decoded table is kept for the whole boot.
 *
 * @return OS_EOK when the table was decoded, also when no unit may be started.
 *         OS_ENOENT when firmware has no DMAR table, which logs nothing.
 *         OS_EBUSY if discovery already decoded a table. Another error if the
 *         table could not be read or was refused. The decoder has logged the
 *         reason then, and no unit is added.
 */
KERNELABI oserr_t KERNELAPI
X86IommuUnitsDiscover(void);

/**
 * @brief Tells how the PCI functions of one segment do DMA.
 *
 * The answer is one kind for the whole segment, because a PCI root asks once
 * for all its functions:
 * - Direct DMA without a limit when no DMAR table was decoded, when the table
 *   has no unit for the segment, or when a unit of the segment may not be
 *   started. No unit of the segment translates then.
 * - No route (OS_ENOTSUPPORTED in Status) when firmware left a unit of the
 *   segment translating. The same holds when only a part of its units could
 *   be added to the boot unit list, as those will block DMA they do not know.
 * - Translated DMA when every unit of the segment was added to the boot unit
 *   list. The limit is the lowest device address limit of these units.
 * DMA is always coherent with the CPU caches.
 *
 * The translated answer is given while the units still wait to be started. It
 * does not change when a start fails. X86IommuUnitsResolvePci then refuses the
 * functions behind that unit.
 *
 * @param segment  PCI segment group of the root.
 * @param routeOut Receives the answer. Unchanged when it is not written.
 * @return OS_EOK when routeOut was written, also when there is no route.
 *         OS_EINVALPARAMS if routeOut is NULL. Another error if the limit of a
 *         unit could not be read.
 */
KERNELABI oserr_t KERNELAPI
X86IommuUnitsGetPciSegmentRoute(
    _In_  uint32_t              segment,
    _Out_ OSFirmwareDmaRoute_t* routeOut);

/**
 * @brief Finds the started unit that translates the DMA of one PCI function.
 *
 * Never blocks. Call DMAIOMMUStartWait first, or a unit that is still
 * starting is reported as not started. The unit is found through the path of
 * the function, because the DMAR table names a device behind a bridge by its
 * path from the root bus. The requester ID alone does not say which bridges
 * are above the function.
 *
 * The route holds the unit, the requester ID as hardware ID, the device
 * address limit of the unit and the coherent cache policy.
 *
 * @param requester The PCI function. Kind must be DMA_REQUESTER_PCI. PathLength
 *                  is 0 when the caller does not know the path.
 * @param routeOut  Receives the route on success. Unchanged on failure.
 * @return OS_EOK on success. OS_EINVALPARAMS if requester or routeOut is NULL
 *         or the path is longer than DMA_PCI_PATH_MAX. OS_ENOENT if no unit
 *         serves the function, also when no table was decoded.
 *         OS_ENOTSUPPORTED if the path is not known or the unit was not
 *         started. Another error if the unit could not be read.
 */
KERNELABI oserr_t KERNELAPI
X86IommuUnitsResolvePci(
    _In_  const OSDmaRequester_t* requester,
    _Out_ DMAIOMMURoute_t*        routeOut);

/**
 * @brief Tells whether the ACPI namespace devices of this machine may use
 * direct DMA.
 *
 * A namespace device is a device that ACPI names and that is not a PCI
 * function. No unit that the kernel starts serves one, so direct DMA works for
 * all of them. The exception is a unit that firmware left translating and that
 * has a device entry for a namespace device. The kernel does not read which
 * ACPI path that entry stands for, so the answer covers every namespace
 * device. Discovery logs one line when this happens. This call logs nothing.
 *
 * @return OS_EOK when direct DMA may be used. OS_ENOTSUPPORTED when a unit that
 *         firmware left translating serves a namespace device.
 */
KERNELABI oserr_t KERNELAPI
X86IommuUnitsCheckNamespaceDevices(void);

#endif //!__X86_IOMMU_UNITS_H__
