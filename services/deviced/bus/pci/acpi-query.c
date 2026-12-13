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
 * The ACPI PCI query of the PCI code. See acpi-query.h.
 */

#include <bus/pci/acpi-query.h>

#if defined(__OSCONFIG_ACPI_SUPPORT)
#include <firmware/acpi/namespace.h>
#endif

oserr_t
PciAcpiQuery(
    _In_  const struct AcpiPciQuery* query,
    _Out_ union AcpiPciResult*       result)
{
#if defined(__OSCONFIG_ACPI_SUPPORT)
    return AcpiNamespacePciQuery(query, result);
#else
    // A build without ACPI has no namespace to ask.
    (void)query;
    (void)result;
    return OS_ENOTSUPPORTED;
#endif
}
