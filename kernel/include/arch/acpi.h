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
 */

#ifndef __VALI_ARCH_ACPI_H__
#define __VALI_ARCH_ACPI_H__

#include <os/osdefs.h>
#include <acpi.h>
#include <os/types/acpi_pci.h>
#include <os/types/firmware.h>

/**
 * @brief Reads ACPI tables needed to configure this architecture's platform.
 *
 * Kernel memory allocation and mapping must be ready, and AcpiInitializeEarly
 * must have read the tables with the kernel's table reader (firmware/acpi/tables.h).
 * AcpiAvailable reports table availability before this hook runs. The hook
 * reads tables with AcpiTableFind and publishes only validated platform
 * descriptions. Interrupt delivery, timer startup and secondary-CPU startup
 * run later. This routine must not load the AML namespace.
 *
 * @return OS_EOK when platform discovery succeeded, otherwise an error that
 *         the machine initialization path must handle before starting devices.
 *         Failure does not make the shared table manager unavailable.
 */
__EXTERN oserr_t
ArchAcpiInitialize(void);

/**
 * @brief Searches the places this architecture defines for the RSDP, when the
 * loader passed no UEFI configuration table that names one.
 *
 * x86 searches the BIOS areas the way ACPICA's AcpiFindRootPointer does: the
 * first KiB of the extended BIOS data area, then 0xE0000 to 0xFFFFF, on
 * 16-byte steps, for an RSDP with a valid signature and checksum. AArch64
 * firmware only passes the RSDP through UEFI, so it has nothing to search.
 *
 * Called once by AcpiTablesInitialize, before the other CPUs start. The search
 * maps memory with AcpiTableMapPhysical and removes those mappings again.
 *
 * @param physicalOut Receives the physical address of the RSDP.
 * @return OS_EOK when found, OS_ENOENT when there is none, or another error
 *         if the memory to search can't be mapped.
 */
KERNELABI oserr_t KERNELAPI
ArchAcpiSearchRootPointer(
    _Out_ uint64_t* physicalOut);

/**
 * @brief Tells what the firmware tables say about the DMA of the PCI root of
 * one segment (docs/acpi-device-bus-design.md, D11). FirmwareDmaQuery calls
 * it.
 *
 * Only tables and the state of the IOMMU units are read, never AML. AArch64
 * refuses a system with a VIOT, then asks the IORT for direct DMA, and for
 * translated DMA through an SMMU unit the kernel starts when the IORT refuses
 * direct DMA. x86 always answers coherent DMA, and reads the Intel VT-d units
 * of the segment in builds with VALI_X86_IOMMU. The answer is translated DMA
 * when every unit of the segment may be started. There is no route
 * (OS_ENOTSUPPORTED) when firmware left one of them translating, or when only
 * some of them could be added to the list of units to start. Any other segment
 * gets direct DMA without a limit. The _CCA and _DMA objects of the root are
 * AML, so the caller checks them.
 *
 * @param segment  PCI segment group.
 * @param routeOut Receives the answer. Status is OS_EOK with a route, or the
 *                 reason there is none.
 * @return OS_EOK when routeOut was written, OS_EINVALPARAMS when it is NULL.
 */
KERNELABI oserr_t KERNELAPI
ArchAcpiGetPciSegmentDma(
    _In_  uint32_t              segment,
    _Out_ OSFirmwareDmaRoute_t* routeOut);

#endif //!__VALI_ARCH_ACPI_H__
