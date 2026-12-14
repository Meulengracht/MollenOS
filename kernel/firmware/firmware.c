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
 * Firmware tables (ACPI and DeviceTree)
 */

#define __MODULE "FIRM"

#include <debug.h>
#include <firmware/dt/devicetree.h>
#include <firmware/firmware.h>
#include <string.h>

#ifdef __OSCONFIG_ACPI_SUPPORT
#include <firmware/acpi/acpi.h>
#include <firmware/acpi/tables.h>
#endif

struct __FirmwareHost {
    unsigned int Source;
    oserr_t     (*Query)(OSFirmwareInfo_t* infoOut);
    oserr_t     (*Locate)(const OSFirmwareTableKey_t* key, const void** dataOut, OSFirmwareTable_t* tableOut);
};

#ifdef __OSCONFIG_ACPI_SUPPORT
static oserr_t
__AcpiQuery(
    _In_ OSFirmwareInfo_t* infoOut)
{
    const ACPI_TABLE_FADT* fadt;
    oserr_t                status;

    if (AcpiAvailable() == ACPI_NOT_AVAILABLE) {
        return OS_ENOENT;
    }

    // The values come from the kernel's FADT copy. Without an FADT they stay
    // zero, as they did with ACPICA's zeroed copy.
    status = AcpiTableGetFadt(&fadt);
    if (status == OS_EOK) {
        infoOut->Acpi.Revision     = (uint8_t)((fadt->Header.Revision << 4) | (fadt->MinorRevision & 0xF));
        infoOut->Acpi.Century      = fadt->Century;
        infoOut->Acpi.IaBootFlags  = fadt->BootFlags;
        infoOut->Acpi.ArmBootFlags = fadt->ArmBootFlags;
    } else if (status != OS_ENOENT) {
        ERROR("__AcpiQuery reading the FADT copy failed: %u", status);
        return status;
    }

    // deviced starts its own copy of ACPICA's table manager from this
    // address: the UEFI configuration table, or the BIOS area on x86.
    status = AcpiTableGetRootPointer(&infoOut->Acpi.RsdpAddress);
    if (status != OS_EOK) {
        ERROR("__AcpiQuery the RSDP address is unknown: %u", status);
        return status;
    }
    return OS_EOK;
}

static oserr_t
__AcpiLocate(
    _In_  const OSFirmwareTableKey_t* key,
    _Out_ const void**                dataOut,
    _Out_ OSFirmwareTable_t*          tableOut)
{
    const ACPI_TABLE_HEADER* header;
    oserr_t                  status;

    if (AcpiAvailable() == ACPI_NOT_AVAILABLE) {
        return OS_ENOENT;
    }

    // Instances count from 0 both here and in the table reader. The table
    // stays mapped for good, so the caller may keep the pointer.
    status = AcpiTableFind(&key->Signature[0], key->Instance, &header);
    if (status != OS_EOK) {
        return status;
    }

    *dataOut           = header;
    tableOut->Length   = header->Length;
    tableOut->Revision = header->Revision;
    return OS_EOK;
}
#endif

static oserr_t
__DeviceTreeQuery(
    _In_ OSFirmwareInfo_t* infoOut)
{
    const DeviceTree_t* tree = DeviceTreeGet();
    if (tree == NULL) {
        return OS_ENOENT;
    }
    infoOut->DeviceTree.Size = tree->Size;
    return OS_EOK;
}

static oserr_t
__DeviceTreeLocate(
    _In_  const OSFirmwareTableKey_t* key,
    _Out_ const void**                dataOut,
    _Out_ OSFirmwareTable_t*          tableOut)
{
    const DeviceTree_t* tree = DeviceTreeGet();
    if (tree == NULL || key->Instance != 0) {
        return OS_ENOENT;
    }

    *dataOut           = tree->Blob;
    tableOut->Length   = tree->Size;
    tableOut->Revision = tree->Version;
    return OS_EOK;
}

// Ordered by preference, the first available host is the primary one.
static const struct __FirmwareHost g_firmwareHosts[] = {
#ifdef __OSCONFIG_ACPI_SUPPORT
    { OSFIRMWARE_ACPI, __AcpiQuery, __AcpiLocate },
#endif
    { OSFIRMWARE_DEVICETREE, __DeviceTreeQuery, __DeviceTreeLocate },
};

oserr_t
FirmwareQuery(
    _Out_ OSFirmwareInfo_t* infoOut)
{
    memset(infoOut, 0, sizeof(OSFirmwareInfo_t));
    for (size_t i = 0; i < SIZEOF_ARRAY(g_firmwareHosts); i++) {
        if (g_firmwareHosts[i].Query(infoOut) != OS_EOK) {
            continue;
        }

        infoOut->Available |= g_firmwareHosts[i].Source;
        if (infoOut->Primary == OSFIRMWARE_NONE) {
            infoOut->Primary = g_firmwareHosts[i].Source;
        }
    }
    return OS_EOK;
}

oserr_t
FirmwareLocate(
    _In_  const OSFirmwareTableKey_t* key,
    _Out_ const void**                dataOut,
    _Out_ OSFirmwareTable_t*          tableOut)
{
    for (size_t i = 0; i < SIZEOF_ARRAY(g_firmwareHosts); i++) {
        if (g_firmwareHosts[i].Source == key->Source) {
            return g_firmwareHosts[i].Locate(key, dataOut, tableOut);
        }
    }
    return OS_ENOENT;
}
