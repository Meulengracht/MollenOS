/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * ACPICA's table manager in deviced (stage A2 of
 * docs/acpi-device-bus-design.md). tables.c implements this header.
 *
 * This header offers the table manager, the first ACPICA step of deviced.
 * The steps that load the namespace or run AML are in namespace.h.
 * testing/acpi/kernel_no_aml_test.py fails if a deviced file outside
 * firmware/acpi calls ACPICA.
 */

#ifndef __FIRMWARE_ACPI_TABLES_H__
#define __FIRMWARE_ACPI_TABLES_H__

#include <os/osdefs.h>
#include <startup.h>

/**
 * @brief Starts ACPICA's table manager and logs the list of ACPI tables.
 *
 * A startup step. The first call asks the kernel for the RSDP
 * (FirmwareQuery), starts the table manager from it (AcpiInitializeSubsystem
 * and AcpiInitializeTables), which logs one line per table, reads every
 * table once and logs one summary line. Every table is read from physical
 * memory through FirmwareMemoryMap.
 * No AML runs and no namespace is loaded. Later calls report the result of
 * the first call again, as the table manager can only be started once.
 *
 * @param result Caller-provided storage. Complete when the tables were
 *               listed or the system has no ACPI tables. Failed when the
 *               table manager could not start. The failure is logged.
 */
__EXTERN void
AcpiTablesStart(
    _Out_ struct DmStartupResult* result);

/**
 * @brief Tells whether AcpiTablesStart has started the table manager.
 *
 * The namespace step (namespace.c) asks this before it loads the namespace,
 * as it needs the tables that AcpiTablesStart read.
 *
 * @return OS_EOK when the tables are read. OS_ENOENT when the system has no
 *         ACPI tables. OS_EINCOMPLETE when AcpiTablesStart has not run yet.
 *         The error of AcpiTablesStart when it failed.
 */
__EXTERN oserr_t
AcpiTablesStatus(void);

#endif //!__FIRMWARE_ACPI_TABLES_H__
