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

#ifndef __KERNEL_ACPI_PCI_H__
#define __KERNEL_ACPI_PCI_H__

#include <acpiinterface.h>
#include <os/types/acpi_pci.h>

/**
 * @brief What the firmware tells us about DMA for one PCI root. Devices use DMA
 * to read and write memory without the CPU copying every byte.
 *
 * CoherencyPresent is true when a _CCA value was found, so that a missing _CCA
 * can be told apart from a _CCA that is set to zero. Coherent is that _CCA value
 * (true means devices see the same memory as the CPU caches). HasDma is true if a
 * _DMA object exists on the way down to the root or anywhere below it, even if
 * the object is empty.
 */
typedef struct AcpiPciDmaProperties {
    bool CoherencyPresent;
    bool Coherent;
    bool HasDma;
} AcpiPciDmaProperties_t;

/**
 * @brief Validates the MCFG table, which must be done before namespace loading
 * can run PCI_Config AML. The ACPICA table manager and the kernel memory
 * manager must both be initialized. Once validated, the table is never released.
 */
void
AcpiPciInitializeConfig(void);

/**
 * @brief Builds the list of PCI roots after the namespace has been initialized.
 * The list does not change afterwards. Must be called once before userspace is
 * started. If any root is invalid, the whole list is rejected, as the missing
 * ranges could make the remaining roots look unambiguous when they are not.
 */
void
AcpiPciScan(void);

/**
 * @brief Reads the DMA information the firmware gave for a PCI root. Call this
 * only after the whole ACPI namespace has been loaded.
 *
 * It finds the first _CCA value that applies to the root and checks whether a
 * _DMA object exists. The contents of _DMA are not read. The walk stops at a
 * fixed number of objects and levels. The architecture code decides what to do
 * with the result.
 *
 * @return OS_EOK on success. OS_ENOTSUPPORTED if the walk limit was reached or
 *         \_SB does not exist. Another error if a value is invalid or the
 *         firmware code fails. On failure propertiesOut is not changed.
 */
KERNELABI oserr_t KERNELAPI
AcpiPciReadDmaProperties(
    _In_  ACPI_HANDLE             rootHandle,
    _Out_ AcpiPciDmaProperties_t* propertiesOut);

/**
 * @brief Answers an ACPI PCI query from userspace, using the list of PCI roots
 * built by AcpiPciScan.
 *
 * @param query  The request, already copied from userspace by the syscall layer.
 * @param result A zero-initialized result, which is only copied out on success.
 * @return OS_EOK, OS_ENOENT if the item does not exist, or a validation/AML error.
 */
oserr_t
AcpiPciQuery(
    _In_  const struct AcpiPciQuery* query,
    _Out_ union AcpiPciResult*      result);

/**
 * @brief Copies the memory windows of the PCI root that covers one bus.
 *
 * The memory windows are the bus address ranges that the host bridge forwards
 * from the CPU to the PCI bus. Port I/O windows are left out. A device
 * address inside a memory window can be taken by another device on the bus
 * and never reach the IOMMU, so translated DMA must not use these ranges.
 *
 * Call after AcpiPciScan. The list of roots does not change after the scan,
 * so no lock is taken.
 *
 * @param segment  PCI segment group of the bus.
 * @param bus      Bus number.
 * @param windows  Receives the windows, as copies with bus and CPU addresses.
 * @param capacity Number of entries that windows can hold.
 * @param countOut Receives the number of windows written. It can be 0.
 * @return OS_EOK on success. OS_EINVALPARAMS if windows or countOut is NULL.
 *         OS_ENOENT if no root covers the bus. OS_ENOTSUPPORTED if the root
 *         has more memory windows than capacity, since a partial list would
 *         leave ranges unprotected. The error from the root scan if it
 *         failed. Nothing is written on failure.
 */
KERNELABI oserr_t KERNELAPI
AcpiPciGetMemoryWindows(
    _In_  uint32_t                 segment,
    _In_  uint8_t                  bus,
    _Out_ struct PciAddressWindow* windows,
    _In_  uint32_t                 capacity,
    _Out_ uint32_t*                countOut);

/**
 * @brief Looks up an interrupt route in the _PRT of a single bus. No swizzling
 * through PCI bridges is done here.
 *
 * @param bus    The namespace bus, selected by the already validated bridge path.
 * @param query  The validated device/function and INTx pin (1-based).
 * @param result Receives the full GSI and the interrupt conform flags.
 * @return OS_ENOENT if no route matched. Any other error must be returned as
 *         is, without swizzling.
 */
oserr_t
AcpiPciRoute(
    _In_  ACPI_HANDLE               bus,
    _In_  const struct AcpiPciQuery* query,
    _Out_ struct AcpiPciInterrupt*   result);

/**
 * @brief Reads or writes PCI configuration space for AML, with bounds and
 * segment checks. No hosts are enumerated or device resources allocated.
 *
 * @param id    ACPICA's segment, bus, device and function.
 * @param reg   Byte offset in the function's configuration space.
 * @param value The value to write, or receives the value read.
 * @param width Access size (8, 16 or 32 bits).
 * @param write Non-zero for a write.
 * @return ACPICA status. Invalid or unsupported accesses never touch hardware.
 */
ACPI_STATUS
AcpiPciConfig(
    _In_    ACPI_PCI_ID* id,
    _In_    UINT32       reg,
    _InOut_ UINT64*      value,
    _In_    UINT32       width,
    _In_    int          write);

#endif //!__KERNEL_ACPI_PCI_H__
