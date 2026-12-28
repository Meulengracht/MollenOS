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
 * The PCI facts that deviced reads from the ACPI namespace (stage A3 of
 * docs/acpi-device-bus-design.md):
 *   pci-roots.c    the PCI roots, their bus ranges and windows (_STA, _SEG,
 *                  _BBN, _CRS), the ACPI node of a PCI function, and the
 *                  answer to a PCI query.
 *   pci-motherboard.c
 *                  the ranges of the motherboard devices (PNP0C01, PNP0C02).
 *   pci-dma.c      _CCA and _DMA of a root, combined with what the kernel's
 *                  tables say (FirmwareDmaQuery).
 *   pci-routing.c  _PRT and the link devices of PCI interrupt routes.
 *   pci-config.c   PCI configuration space for AML, through ECAM from MCFG.
 *
 * Every function here calls ACPICA, so it must run on the AML thread
 * (namespace.c).
 */

#ifndef __FIRMWARE_ACPI_PCI_H__
#define __FIRMWARE_ACPI_PCI_H__

#include <firmware/acpi/acpica.h>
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
 * @brief Finds the MCFG table, which must be done before namespace loading can
 * run PCI_Config AML. The table manager must be started. Once validated, the
 * table is never released.
 */
__EXTERN void
AcpiPciInitializeConfig(void);

/**
 * @brief Builds the list of PCI roots after the namespace has been initialized.
 * The list does not change afterwards. A fault in one root never costs another
 * root. A root is left out, with one error line, when its bus range is missing
 * or wrong, when _BBN disagrees with it, or when an earlier root has the same
 * buses. A window that can't be used is left out, with one warning, and its
 * range is reported with PCI_WINDOW_LEFT_OUT. Only a lack of memory rejects the
 * whole list. Each root that is kept is logged with one line.
 *
 * Once the roots are listed, it also reads the motherboard ranges
 * (AcpiPciReadMotherboard).
 */
__EXTERN void
AcpiPciScan(void);

/**
 * @brief Builds the list of address ranges that the motherboard devices use
 * (PNP0C01 and PNP0C02, in _HID or _CID). AcpiPciScan calls it once. The list
 * does not change afterwards.
 *
 * _CRS is run once for each device that is present. A device whose _CRS fails
 * logs one warning, and the others are still read. A lack of memory rejects the
 * whole list, but not the PCI roots.
 */
__EXTERN void
AcpiPciReadMotherboard(void);

/**
 * @brief Gets one range of the list from AcpiPciReadMotherboard.
 *
 * @param index The range, counted from 0.
 * @param range Receives the range. Space tells ports from memory. BusBase and
 *              PhysicalBase both hold the address that the CPU uses.
 * @return OS_EOK. OS_ENOENT after the last range, or when the list was not
 *         built. The error that rejected the list.
 */
__EXTERN oserr_t
AcpiPciMotherboardRange(
    _In_  uint32_t                 index,
    _Out_ struct PciAddressWindow* range);

/**
 * @brief Reads the DMA information the firmware gave for a PCI root. Call this
 * only after the whole ACPI namespace has been loaded.
 *
 * It finds the first _CCA value that applies to the root and checks whether a
 * _DMA object exists. The contents of _DMA are not read. The walk stops at a
 * fixed number of objects and levels.
 *
 * @return OS_EOK on success. OS_ENOTSUPPORTED if the walk limit was reached or
 *         \_SB does not exist. Another error if a value is invalid or the
 *         firmware code fails. On failure propertiesOut is not changed.
 */
__EXTERN oserr_t
AcpiPciReadDmaProperties(
    _In_  ACPI_HANDLE             rootHandle,
    _Out_ AcpiPciDmaProperties_t* propertiesOut);

/**
 * @brief Works out how devices below one PCI root may use DMA.
 *
 * Reads _CCA and _DMA (AcpiPciReadDmaProperties) and asks the kernel what the
 * firmware tables say about the root's segment (FirmwareDmaQuery). On AArch64
 * DMA needs a _CCA of 1, no _DMA object and a route in the tables. When _CCA
 * and the coherency in the tables disagree, the root gets no DMA and one line
 * is logged (docs/acpi-device-bus-design.md, D11).
 *
 * @param rootHandle The namespace handle of the root.
 * @param root       The root, with its Id and Segment set.
 * @param dmaOut     Receives the DMA rules of the root.
 * @return OS_EOK on success. OS_ENOTSUPPORTED if the firmware gives no usable
 *         DMA for the root. Another error if the namespace read or the query
 *         failed. On failure dmaOut is not changed.
 */
__EXTERN oserr_t
AcpiPciGetRootDma(
    _In_  ACPI_HANDLE               rootHandle,
    _In_  const struct AcpiPciRoot* root,
    _Out_ AcpiPciDma_t*             dmaOut);

/**
 * @brief Answers a PCI query from the list of PCI roots built by AcpiPciScan.
 * The query has the form of os/types/acpi_pci.h, which deviced's PCI code
 * uses (bus/pci/acpi-query.h).
 *
 * @param query  The request.
 * @param result A zero-initialized result.
 * @return OS_EOK, OS_ENOENT if the item does not exist, or a validation/AML error.
 */
__EXTERN oserr_t
AcpiPciQuery(
    _In_  const struct AcpiPciQuery* query,
    _Out_ union AcpiPciResult*       result);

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
__EXTERN oserr_t
AcpiPciRoute(
    _In_  ACPI_HANDLE                bus,
    _In_  const struct AcpiPciQuery* query,
    _Out_ struct AcpiPciInterrupt*   result);

/**
 * @brief Tells the firmware that interrupts go through the I/O APIC, by
 * running \_PIC(1). _PRT answers the routes of the interrupt controller that
 * \_PIC names, so this runs before anything reads a _PRT. A missing \_PIC is
 * fine, and a failing one is logged. x86 only: elsewhere it does nothing.
 */
__EXTERN void
AcpiPciSetInterruptModel(void);

/**
 * @brief Sets up the PCI interrupt link devices of every _PRT, as the
 * kernel's namespace scan did on x86. Runs once, after \_PIC and _OSC and
 * before the PCI roots are scanned.
 *
 * Every present device with a _PRT is read in namespace order. A route to a
 * GSI takes no part in the choice. A link that has a current IRQ (its _CRS
 * names one that its _PRS lists) keeps it. A link without one gets the IRQ of
 * its _PRS with the lowest penalty through _SRS, as Linux's
 * drivers/acpi/pci_link.c picks it (see pci-routing.c). A link or _PRT that fails
 * is logged, and the devices behind it get no interrupt. x86 only: elsewhere
 * it does nothing.
 */
__EXTERN void
AcpiPciLinksSetup(void);

/**
 * @brief Finds the interrupt behind a named link in a PCI interrupt route.
 *
 * Some routes in the _PRT table do not name an interrupt directly. They name a
 * link device instead. The caller has already checked the route, and
 * route->Source holds the link name. The name is looked up starting from bus,
 * and the interrupt the link's _CRS gives is returned. On x86 the trigger,
 * polarity and sharing come from the link's _PRS entry for that IRQ, as
 * AcpiPciLinksSetup left it. Nothing is assigned or reconfigured here.
 *
 * @return OS_EOK on success. OS_ENOTSUPPORTED if this kind of link cannot be
 *         handled. Another error if the lookup fails or the link resource is
 *         invalid. On failure result is not changed.
 */
__EXTERN oserr_t
AcpiPciResolveLink(
    _In_  ACPI_HANDLE                   bus,
    _In_  const ACPI_PCI_ROUTING_TABLE* route,
    _Out_ struct AcpiPciInterrupt*      result);

#endif //!__FIRMWARE_ACPI_PCI_H__
