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

/**
 * @brief Reads ACPI tables needed to configure this architecture's platform.
 *
 * Kernel memory allocation and mapping must be ready, and AcpiInitializeEarly
 * must have initialized ACPICA's table manager. AcpiAvailable reports table
 * availability before this hook runs. The hook must release each AcpiGetTable
 * reference with AcpiPutTable and publish only validated platform descriptions.
 * Interrupt delivery, timer startup and secondary-CPU startup run later.
 * This routine must not initialize ACPICA again or load the AML namespace.
 *
 * @return OS_EOK when platform discovery succeeded, otherwise an error that
 *         the machine initialization path must handle before starting devices.
 *         Failure does not make the shared table manager unavailable.
 */
__EXTERN oserr_t
ArchAcpiInitialize(void);

/**
 * @brief Works out how devices below one PCI root are allowed to use DMA.
 *
 * This is called while the PCI roots are discovered, after the ACPI namespace
 * has been loaded. Each architecture decides what it accepts: what happens when
 * the firmware says nothing about cache coherency, which namespace layouts it
 * can handle, and which other firmware tables it must check. The answer is
 * stored with the root before any user-space program runs. No device is touched.
 *
 * @return OS_EOK on success. OS_ENOTSUPPORTED if the firmware information is
 *         missing or this architecture cannot use it. Another error if the
 *         information is invalid or memory runs out. On failure dmaOut is not
 *         changed.
 */
KERNELABI oserr_t KERNELAPI
ArchAcpiGetPciDma(
    _In_  ACPI_HANDLE               rootHandle,
    _In_  const struct AcpiPciRoot*  root,
    _Out_ AcpiPciDma_t*             dmaOut);

/**
 * @brief Finds the interrupt behind a named link in a PCI interrupt route.
 *
 * Some routes in the _PRT table do not name an interrupt directly. They name a
 * link object instead, and the interrupt is found by looking that object up.
 * The caller has already checked the route, and route->Source holds the link
 * name. The name is looked up starting from bus, and the interrupt that is
 * already set up for it is returned. Nothing is assigned or reconfigured here.
 *
 * @return OS_EOK on success. OS_ENOTSUPPORTED if this kind of link cannot be
 *         handled. Another error if the lookup fails or the link resource is
 *         invalid. On failure result is not changed.
 */
KERNELABI oserr_t KERNELAPI
ArchAcpiResolvePciLink(
    _In_  ACPI_HANDLE                   bus,
    _In_  const ACPI_PCI_ROUTING_TABLE* route,
    _Out_ struct AcpiPciInterrupt*      result);

/**
 * @brief Selects the cache attributes to use when ACPICA maps a physical range.
 *
 * Memory initialization must have completed. The range must not be empty, must
 * be page aligned, and the OSL must already have checked it for overflow. Only
 * cache and device flags are returned, and the OSL adds the allocation and
 * lifetime flags itself. If this fails, the range must be left unmapped.
 *
 * Each architecture decides which ranges it accepts and which cache settings
 * they get. On some architectures, two mappings of the same memory with
 * different cache settings can return stale data. There the flags must match
 * the cache settings that the kernel and the firmware already use for that
 * memory, and a range whose settings can't be told is refused.
 *
 * @param physical The physical address of the first page.
 * @param length The number of bytes, rounded up to whole pages.
 * @param flags Receives the MAPPING_* cache flags for this architecture.
 * @return OS_EOK, or an error if the range can't be mapped safely.
 */
__EXTERN oserr_t
ArchAcpiGetMappingFlags(
    _In_  uint64_t      physical,
    _In_  size_t        length,
    _Out_ unsigned int* flags);

#endif //!__VALI_ARCH_ACPI_H__
