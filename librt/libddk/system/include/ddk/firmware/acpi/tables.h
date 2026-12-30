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
 * ACPI table definitions and AcpiQueryTable. Kept separate from
 * <ddk/firmware/acpi.h> so callers that only read AcpiDescriptor_t do not
 * pull in the vendored ACPICA table headers.
 */

#ifndef __DDK_FIRMWARE_ACPI_TABLES_H__
#define __DDK_FIRMWARE_ACPI_TABLES_H__

#include <ddk/ddkdefs.h>
#include <ddk/firmware/acpi/acsetup.h>
#include <ddk/firmware/acpi/actypes.h>
#include <ddk/firmware/acpi/actbl.h>
#include <ddk/firmware/acpi/actbl1.h>
#include <ddk/firmware/acpi/actbl2.h>
#include <ddk/firmware/acpi/actbl3.h>

_CODE_BEGIN

/**
 * @brief Copies the ACPI table with the given signature into an allocated buffer.
 * The caller must free the buffer after use.
 *
 * @param signature The four-character table signature, followed by a null byte.
 * @param tableOut Receives the allocated table on success.
 * @return OS_EOK on success, or an error if the table cannot be read or allocated.
 */
DDKDECL(oserr_t,
AcpiQueryTable(
    _In_  const char*         signature,
    _Out_ ACPI_TABLE_HEADER** tableOut));

_CODE_END
#endif //!__DDK_FIRMWARE_ACPI_TABLES_H__
