/* MollenOS
 *
 * Copyright 2011 - 2017, Philip Meulengracht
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
 * Early ACPI setup of the kernel: the static tables and whether they exist.
 */

#ifndef __ACPI_INTERFACE_H__
#define __ACPI_INTERFACE_H__

#include <os/osdefs.h>
#include <acpi.h>

#define ACPI_NOT_AVAILABLE      0
#define ACPI_AVAILABLE          1

/**
 * @brief Reads the ACPI tables and discovers the platform.
 *
 * Call once after kernel allocation and mapping are ready. The kernel's table
 * reader (firmware/acpi/tables.h) reads the tables, then ArchAcpiInitialize describes
 * the platform. AcpiAvailable reports table availability independently of the
 * hook's result.
 *
 * @return OS_EOK on success, or a table reader or platform-discovery error.
 */
KERNELAPI oserr_t KERNELABI
AcpiInitializeEarly(void);

/* This returns ACPI_NOT_AVAILABLE if ACPI is not available
 * on the system, or ACPI_AVAILABLE if acpi is available */
KERNELAPI int KERNELABI
AcpiAvailable(void);

#endif //!__ACPI_INTERFACE_H__
