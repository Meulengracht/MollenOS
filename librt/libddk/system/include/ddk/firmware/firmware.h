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
 * Firmware table interface (ACPI and DeviceTree)
 */

#ifndef __DDK_FIRMWARE_FIRMWARE_H__
#define __DDK_FIRMWARE_FIRMWARE_H__

#include <ddk/ddkdefs.h>
#include <os/types/firmware.h>

_CODE_BEGIN

/**
 * @brief Queries which firmware descriptions are available on the system.
 */
DDKDECL(oserr_t,
FirmwareQuery(
    _Out_ OSFirmwareInfo_t* infoOut));

/**
 * @brief Locates a firmware table and returns its size without copying it.
 * @return OS_ENOENT if the table does not exist.
 */
DDKDECL(oserr_t,
FirmwareTableLocate(
    _In_  const OSFirmwareTableKey_t* key,
    _Out_ OSFirmwareTable_t*          tableOut));

/**
 * @brief Copies a firmware table into the buffer provided.
 * @return OS_EBUFFER if the buffer is too small, <lengthOut> then contains the required size.
 */
DDKDECL(oserr_t,
FirmwareTableRead(
    _In_  const OSFirmwareTableKey_t* key,
    _In_  void*                       buffer,
    _In_  size_t                      size,
    _Out_ size_t*                     lengthOut));

/**
 * @brief Maps a read-only view of a firmware table into the calling process. The mapping
 * must be released with FirmwareTableUnmap.
 */
DDKDECL(oserr_t,
FirmwareTableMap(
    _In_  const OSFirmwareTableKey_t* key,
    _Out_ const void**                mappingOut,
    _Out_ size_t*                     lengthOut));

/**
 * @brief Unmaps a previously mapped firmware table.
 */
DDKDECL(oserr_t,
FirmwareTableUnmap(
    _In_ const void* mapping,
    _In_ size_t      length));

/**
 * @brief Maps physical memory that firmware describes, for the AML
 * interpreter (ACPI tables, SystemMemory operation regions).
 *
 * The kernel picks the memory type from what the range holds, and refuses RAM
 * it uses itself. The caller needs CAPABILITY_FIRMWARE_ACCESS. The mapping
 * must be removed with FirmwareMemoryUnmap.
 *
 * @param request    The physical range. It does not need to be page aligned.
 * @param mappingOut Receives the address of the first requested byte, the
 *                   length and the memory kind (enum OSFirmwareMemoryKind).
 * @return OS_EOK. OS_EINVALPARAMS for a missing pointer or an empty or
 *         wrapping range. OS_EPERMISSIONS for RAM of the kernel or a missing
 *         capability. OS_ENOTSUPPORTED for a range the kernel can't map with
 *         one memory type. The kernel logs why it refused a range.
 */
DDKDECL(oserr_t,
FirmwareMemoryMap(
    _In_  const OSFirmwareMemoryRequest_t* request,
    _Out_ OSFirmwareMemoryMapping_t*       mappingOut));

/**
 * @brief Removes a mapping made by FirmwareMemoryMap.
 *
 * @param address The Address that FirmwareMemoryMap returned.
 * @param length  The Length that FirmwareMemoryMap returned.
 * @return OS_EOK, or OS_EINVALPARAMS when the range is not a mapping of
 *         FirmwareMemoryMap.
 */
DDKDECL(oserr_t,
FirmwareMemoryUnmap(
    _In_ void*  address,
    _In_ size_t length));

/**
 * @brief Finds the entry of the firmware memory map with the lowest address in
 * a physical range.
 *
 * Only the part of the entry that lies in the range is reported. To list every
 * entry of a range, call this again with a range that starts right after the
 * answer. The caller needs CAPABILITY_FIRMWARE_ACCESS.
 *
 * @param range    The physical range to search. It may end at the last 64-bit
 *                 address.
 * @param entryOut Receives the entry. Untouched on failure.
 * @return OS_EOK when an entry was found. OS_ENOENT when no entry lies in the
 *         range. OS_EINVALPARAMS for a missing pointer or an empty or wrapping
 *         range. OS_EPERMISSIONS for a missing capability. OS_EINCOMPLETE when
 *         the kernel had no room for the whole map, so that nobody can tell
 *         what lies in the range. OS_ENOTSUPPORTED when it has no map.
 */
DDKDECL(oserr_t,
FirmwareMemoryQuery(
    _In_  const OSFirmwareMemoryRange_t* range,
    _Out_ OSFirmwareMemoryEntry_t*       entryOut));

/**
 * @brief Asks what the firmware tables say about the DMA of a PCI root or of
 * one ACPI namespace device (docs/acpi-device-bus-design.md, D11).
 *
 * The kernel answers from the IORT, VIOT and the state of the IOMMU units,
 * never from AML. The caller combines the answer with the _CCA object of
 * the device. The caller needs CAPABILITY_FIRMWARE_ACCESS.
 *
 * @param query    The question. See OSFirmwareDmaQuery_t.
 * @param routeOut Receives the answer. Its Status says whether there is a
 *                 route. See OSFirmwareDmaRoute_t.
 * @return OS_EOK when routeOut holds an answer. OS_EINVALPARAMS for a
 *         missing pointer, an unknown kind, a segment above 0xFFFF or a path
 *         that is not a valid absolute ACPI path. OS_EPERMISSIONS for a
 *         missing capability. OS_ENOTSUPPORTED for a PCI query on a system
 *         without ACPI.
 */
DDKDECL(oserr_t,
FirmwareDmaQuery(
    _In_  const OSFirmwareDmaQuery_t* query,
    _Out_ OSFirmwareDmaRoute_t*       routeOut));

/**
 * @brief Gives the kernel the SLP_TYPa and SLP_TYPb values of \_S5, which the
 * kernel writes to the PM1 control registers to turn the machine off
 * (docs/acpi-device-bus-design.md, D9). The program that runs the AML
 * interpreter calls it once, after the namespace has loaded. The caller
 * needs CAPABILITY_FIRMWARE_ACCESS.
 *
 * @param sleepState Must be ACPI_STATE_S5 (5).
 * @param sleepTypeA The SLP_TYPa value of \_S5 (0 to 7).
 * @param sleepTypeB The SLP_TYPb value of \_S5 (0 to 7).
 * @return OS_EOK when the values are stored. OS_EEXISTS when values were
 *         stored before. The kernel keeps those. OS_EINVALPARAMS for another
 *         sleep state or a value above 7. OS_EPERMISSIONS for a missing
 *         capability. OS_ENOTSUPPORTED on a system without ACPI.
 */
DDKDECL(oserr_t,
FirmwareSleepValuesSet(
    _In_ uint32_t sleepState,
    _In_ uint8_t  sleepTypeA,
    _In_ uint8_t  sleepTypeB));

_CODE_END
#endif //!__DDK_FIRMWARE_FIRMWARE_H__
