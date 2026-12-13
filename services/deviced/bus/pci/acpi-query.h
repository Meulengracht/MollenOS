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
 * Where the PCI code gets the ACPI facts about its roots: the roots and their
 * bus ranges, their address windows and the INTx route of a device. The AML
 * thread answers (firmware/acpi/namespace.h).
 * acpi-query.c implements this header.
 */

#ifndef __DEVICED_BUS_PCI_ACPI_QUERY_H__
#define __DEVICED_BUS_PCI_ACPI_QUERY_H__

#include <os/osdefs.h>
#include <os/types/acpi_pci.h>

/**
 * @brief Answers one ACPI PCI query.
 *
 * The namespace code answers on the AML thread (firmware/acpi/namespace.h).
 * A build without ACPI answers OS_ENOTSUPPORTED. discovery-acpi.c,
 * host-windows.c and interrupts.c ask through this function.
 *
 * @param query  The query to run. Fields the query type does not use must be
 *               zero.
 * @param result Receives the answer. Must be zero-initialized.
 * @return OS_EOK, or OS_ENOENT when there are no more entries or the device
 *         has no route. Another error when the query was refused or the
 *         firmware lookup failed. On failure result is not changed.
 */
__EXTERN oserr_t
PciAcpiQuery(
    _In_  const struct AcpiPciQuery* query,
    _Out_ union AcpiPciResult*       result);

#endif //!__DEVICED_BUS_PCI_ACPI_QUERY_H__
