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
 * The ACPI requests of the PCI code. See acpi-query.h.
 */

#include <bus/pci/acpi-query.h>
#include <os/syslog.h>

#if defined(__OSCONFIG_ACPI_SUPPORT)
#include <firmware/acpi/evaluate.h>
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

oserr_t
PciAcpiEvaluate(
    _In_    void*                             handle,
    _In_    const char*                       path,
    _InOut_ struct DeviceAcpiEvaluateRequest* request)
{
#if defined(__OSCONFIG_ACPI_SUPPORT)
    oserr_t status;

    // Logs its own refusal.
    status = AcpiEvaluateCheckRequest(path, request);
    if (status != OS_EOK) {
        return status;
    }
    return AcpiNamespaceEvaluate(handle, path, request);
#else
    // A build without ACPI has no node to evaluate.
    (void)handle;
    (void)path;
    (void)request;
    return OS_ENOTSUPPORTED;
#endif
}

oserr_t
PciAcpiPowerOn(
    _In_ void*       handle,
    _In_ const char* path)
{
#if defined(__OSCONFIG_ACPI_SUPPORT)
    DeviceAcpiCall_t call;
    oserr_t          status;

    // AcpiEvaluateCheckRequest is for the requests of drivers and is not asked. It
    // refuses every power method.
    status = DeviceAcpiCallInitialize(&call, "_PS0");
    if (status != OS_EOK) {
        ERROR("PciAcpiPowerOn: the request for _PS0 of %s could not be made (%u)", path, status);
        return status;
    }
    return AcpiNamespaceEvaluate(handle, path, &call.Request);
#else
    // A build without ACPI has no node to switch on.
    (void)handle;
    (void)path;
    return OS_ENOTSUPPORTED;
#endif
}
