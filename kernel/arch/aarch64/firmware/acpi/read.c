/**
 * Copyright, Philip Meulengracht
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

#define __MODULE "ACPI-ARM64"

#include <arm64/acpi.h>
#include <debug.h>

#include "tables.h"

oserr_t
Arm64AcpiReadPlatform(
    _InOut_ struct Arm64AcpiPlatformDescription* description)
{
    oserr_t status;

    if (description == NULL) {
        return OS_EINVALPARAMS;
    }

    status = Arm64AcpiReadFadt(&description->Platform);
    if (status != OS_EOK) {
        ERROR("ARM64 FADT discovery failed: %u", status);
        return status;
    }

    status = Arm64AcpiReadMadt(description);
    if (status != OS_EOK) {
        ERROR("ARM64 MADT discovery failed: %u", status);
        return status;
    }

    status = Arm64AcpiReadGtdt(&description->Platform);
    if (status != OS_EOK) {
        Arm64AcpiReleaseDescription(description, 0);
        ERROR("ARM64 GTDT discovery failed: %u", status);
        return status;
    }

    return OS_EOK;
}

oserr_t
Arm64AcpiCreateIort(
    _InOut_ ArmIortCatalogue_t** catalogueOut)
{
    const ACPI_TABLE_HEADER* header = NULL;
    oserr_t                  status;

    if (catalogueOut == NULL) {
        return OS_EINVALPARAMS;
    }

    if (*catalogueOut != NULL) {
        return OS_EBUSY;
    }

    status = Arm64AcpiGetTable(ACPI_SIG_IORT, sizeof(ACPI_TABLE_IORT), &header);
    if (status != OS_EOK) {
        return status;
    }

    return ArmIortCreate(header, catalogueOut);
}

oserr_t
Arm64AcpiInitializeIort(void)
{
    const ACPI_TABLE_HEADER* header = NULL;
    oserr_t                  status;

    if (ArmIortIsInitialized()) {
        return ArmIortInitialize(NULL, OS_EOK);
    }

    status = Arm64AcpiGetTable(ACPI_SIG_IORT, sizeof(ACPI_TABLE_IORT), &header);
    return ArmIortInitialize(header, status);
}
