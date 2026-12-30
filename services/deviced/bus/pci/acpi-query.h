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
 * bus ranges, their address windows, the INTx route of a device and the ACPI node
 * of a function. An object of that node is evaluated from here too. The AML thread
 * answers (firmware/acpi/namespace.h).
 * acpi-query.c implements this header.
 */

#ifndef __DEVICED_BUS_PCI_ACPI_QUERY_H__
#define __DEVICED_BUS_PCI_ACPI_QUERY_H__

#include <ddk/devices/acpi_evaluate.h>
#include <os/osdefs.h>
#include <os/types/acpi_pci.h>

/**
 * @brief Answers one ACPI PCI query.
 *
 * The namespace code answers on the AML thread (firmware/acpi/namespace.h).
 * A build without ACPI answers OS_ENOTSUPPORTED. discovery-acpi.c,
 * host-windows.c, interrupts.c and acpi-node.c ask through this function.
 *
 * @param query  The query to run. Fields the query type does not use must be
 *               zero.
 * @param result Receives the answer. Must be zero-initialized.
 * @return OS_EOK, or OS_ENOENT when there are no more entries or the device
 *         has no route or no node. Another error when the query was refused or the
 *         firmware lookup failed. On failure result is not changed.
 */
__EXTERN oserr_t
PciAcpiQuery(
    _In_  const struct AcpiPciQuery* query,
    _Out_ union AcpiPciResult*       result);

/**
 * @brief Evaluates one object of the ACPI node of a function for the function's
 * driver. The request is checked first, with the rules of the ACPI device bus
 * (AcpiEvaluateCheckRequest in firmware/acpi/evaluate.h). Waits for the AML thread, at
 * most until the deadline of an evaluation.
 *
 * @param handle  The handle of the node (struct AcpiPciNode).
 * @param path    The path of the node.
 * @param request The request. Receives the result on success, and is left as it was
 *                otherwise.
 * @return OS_EOK, the error of the check, or the error of AcpiNamespaceEvaluate.
 *         OS_ENOTSUPPORTED in a build without ACPI.
 */
__EXTERN oserr_t
PciAcpiEvaluate(
    _In_    void*                             handle,
    _In_    const char*                       path,
    _InOut_ struct DeviceAcpiEvaluateRequest* request);

/**
 * @brief Runs _PS0 of the ACPI node of a function, the method that switches the function
 * on. Only the power step of the PCI bus calls it (power.c). A driver can't ask for it, as
 * PciAcpiEvaluate refuses the name. Waits for the AML thread, at most until the deadline of
 * an evaluation.
 *
 * @param handle The handle of the node (struct AcpiPciNode).
 * @param path   The path of the node.
 * @return OS_EOK when the method ran. OS_ENOENT when the node has no _PS0. Another error of
 *         AcpiNamespaceEvaluate. OS_ENOTSUPPORTED in a build without ACPI.
 */
__EXTERN oserr_t
PciAcpiPowerOn(
    _In_ void*       handle,
    _In_ const char* path);

#endif //!__DEVICED_BUS_PCI_ACPI_QUERY_H__
