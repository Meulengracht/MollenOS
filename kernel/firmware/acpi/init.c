/**
 * MollenOS
 *
 * Copyright 2017, Philip Meulengracht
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
 *
 * ACPI(CA) Table Enumeration Interface
 */

#define __MODULE "ACPI"
#define __TRACE

#include <arch/firmware.h>
#include <firmware/acpi/acpi.h>
#include <firmware/acpi/tables.h>
#include <debug.h>

// Whether the tables could be read.
static int g_acpiStatus = ACPI_NOT_AVAILABLE;

oserr_t
AcpiInitializeEarly(void)
{
    const ACPI_TABLE_HEADER* header;
    oserr_t                  osStatus;
    oserr_t                  tableStatus;
    TRACE("AcpiInitializeEarly()");

    // MachineMemoryInitialize must have completed: the table reader maps the
    // tables through the kernel memory manager. Clear availability until the
    // tables have been read.
    g_acpiStatus = ACPI_NOT_AVAILABLE;

    // The kernel's own reader serves every static table the kernel reads.
    osStatus = AcpiTablesInitialize();
    if (osStatus != OS_EOK) {
        ERROR("AcpiInitializeEarly no usable ACPI tables (acpi disabled %u)", osStatus);
        return osStatus;
    }

    // Availability means tables can be queried, not that the hardware is ready.
    // Publish it before the architecture hook so its table consumers can use
    // the same availability checks as later firmware queries. A hook failure
    // leaves the tables usable for diagnostics and returns to the caller.
    g_acpiStatus = ACPI_AVAILABLE;
    osStatus = ArchAcpiInitialize();

    // Check for ECDT presence and enumerate. This table is not present on
    // any of the modern systems, they instead appear in the acpi namespace
    tableStatus = AcpiTableFind(ACPI_SIG_ECDT, 0, &header);
    if (tableStatus == OS_EOK) {
        TRACE("AcpiInitializeEarly Enumerating the ECDT Table");
        TODO("missing implementation for ACPI ECDT parsing");
    } else if (tableStatus != OS_ENOENT) {
        WARNING("AcpiInitializeEarly reading the ECDT failed: %u", tableStatus);
    }

    // Check for SBST presence and enumerate
    tableStatus = AcpiTableFind(ACPI_SIG_SBST, 0, &header);
    if (tableStatus == OS_EOK) {
        TRACE("AcpiInitializeEarly Parsing the SBST Table");
        TODO("missing implementation for ACPI SBST parsing");
    } else if (tableStatus != OS_ENOENT) {
        WARNING("AcpiInitializeEarly reading the SBST failed: %u", tableStatus);
    }
    return osStatus;
}

int AcpiAvailable(void)
{
    return g_acpiStatus;
}
