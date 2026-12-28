/**
 * MollenOS
 *
 * Copyright 2015, Philip Meulengracht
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

#ifndef __DEVICED_BUS_PCI_INTERRUPTS_H__
#define __DEVICED_BUS_PCI_INTERRUPTS_H__

#include <os/osdefs.h>
#include <os/types/acpi_pci.h>

struct PciDevice;

/**
 * @brief Writes the place of a function into an ACPI PCI query: the root of its
 * host, its device and function number, and the bridges on the path from the root
 * down to it. The namespace code finds the node of the function's bus this way.
 * Bus numbers cannot be used for this, as they do not point to AML nodes and are
 * not unique across segments.
 *
 * @param device The function. Its host must have an ACPI root.
 * @param query  The query. RootId, Address, BridgeCount and Bridges are written.
 * @return OS_EOK, or OS_EINVALPARAMS when the parent chain is broken or has more
 *         than ACPI_PCI_MAX_BRIDGES bridges, which is logged.
 */
__EXTERN oserr_t
PciAcpiQuerySetFunction(
    _In_    const struct PciDevice* device,
    _InOut_ struct AcpiPciQuery*    query);

/**
 * @brief Uses the device's INTx pin to resolve its interrupt line and flags.
 *
 * The device must have a configuration header and a parent chain connected to
 * the host's root device. When the host has no interrupt resolver, ACPI routing
 * is used if available.
 *
 * @param parent The parent PCI device or bridge with an initialized host.
 * @param bus The bus number of the PCI device.
 * @param slot The slot number of the PCI device.
 * @param function The function number of the PCI device.
 * @param pciDevice The PCI device whose InterruptLine and AcpiConform fields are updated.
 */
__EXTERN void
PciResolveInterruptLineAndPin(
    _In_ struct PciDevice* parent,
    _In_ int               bus,
    _In_ int               slot,
    _In_ int               function,
    _In_ struct PciDevice* pciDevice);

#endif // __DEVICED_BUS_PCI_INTERRUPTS_H__
