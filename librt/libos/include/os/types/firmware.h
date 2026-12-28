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
 * Types of the firmware table calls. They describe which firmware
 * descriptions (ACPI, DeviceTree) the system has and identify one table.
 */

#ifndef __OS_TYPES_FIRMWARE_H__
#define __OS_TYPES_FIRMWARE_H__

#include <os/osdefs.h>

enum OSFirmwareSource {
    OSFIRMWARE_NONE       = 0x0,
    OSFIRMWARE_ACPI       = 0x1,
    OSFIRMWARE_DEVICETREE = 0x2
};

typedef struct OSFirmwareInfo {
    // Bitmask of enum OSFirmwareSource values present on this system
    unsigned int Available;
    // The source the kernel used to describe the platform
    unsigned int Primary;
    struct {
        // (FADT major << 4) | FADT minor, matches ACPI_VERSION_*
        uint8_t  Revision;
        uint8_t  Century;
        uint16_t IaBootFlags;
        uint16_t ArmBootFlags;
        // Physical address of the RSDP, the root of the ACPI tables. Map it
        // with FirmwareMemoryMap. Zero when ACPI is not available.
        uint64_t RsdpAddress;
    } Acpi;
    struct {
        uint32_t Size;
    } DeviceTree;
} OSFirmwareInfo_t;

typedef struct OSFirmwareTableKey {
    unsigned int Source;
    // ACPI table signature, ignored for the DeviceTree
    char         Signature[4];
    // Zero-based instance for tables that may repeat (SSDT), must be 0 for the DeviceTree
    unsigned int Instance;
} OSFirmwareTableKey_t;

typedef struct OSFirmwareTable {
    size_t   Length;
    // ACPI header revision, or the FDT format version
    uint32_t Revision;
} OSFirmwareTable_t;

/**
 * The memory type the kernel picked for a FirmwareMemoryMap mapping. It
 * decides which accesses are safe. Device memory must only be accessed with
 * loads and stores that are aligned to their size, as an unaligned access
 * to Device memory faults on AArch64. Normal memory (cached or uncached)
 * allows any access.
 */
enum OSFirmwareMemoryKind {
    // Device registers, mapped as Device memory.
    OSFIRMWAREMEMORY_DEVICE   = 1,
    // Firmware RAM that firmware itself uses with caching on, such as ACPI
    // tables. Mapped as cached Normal memory.
    OSFIRMWAREMEMORY_CACHED   = 2,
    // Firmware RAM mapped as Normal memory with caching off.
    OSFIRMWAREMEMORY_UNCACHED = 3
};

/**
 * The physical range a FirmwareMemoryMap call asks for. The kernel maps the
 * whole pages the range touches.
 */
typedef struct OSFirmwareMemoryRequest {
    // Physical address of the first byte. Does not need to be page aligned.
    uint64_t Physical;
    // Number of bytes. Must not be zero.
    size_t   Length;
} OSFirmwareMemoryRequest_t;

/**
 * The answer of FirmwareMemoryMap. Pass Address and Length unchanged to
 * FirmwareMemoryUnmap to remove the mapping again.
 */
typedef struct OSFirmwareMemoryMapping {
    // Virtual address of the requested physical address itself. The offset
    // into the first page is already added.
    void*    Address;
    // The length that was asked for.
    size_t   Length;
    // enum OSFirmwareMemoryKind
    uint32_t Kind;
} OSFirmwareMemoryMapping_t;

/**
 * The physical range a FirmwareMemoryQuery call searches. Both fields are 64
 * bits wide on every architecture, as PCI windows can lie above 4 GiB.
 */
typedef struct OSFirmwareMemoryRange {
    // Physical address of the first byte.
    uint64_t Base;
    // Number of bytes. Must not be zero.
    uint64_t Length;
} OSFirmwareMemoryRange_t;

/**
 * What an entry of the firmware memory map holds.
 */
enum OSFirmwareMemoryEntryType {
    // RAM that the kernel uses or hands out.
    OSFIRMWAREMEMORYENTRY_RAM      = 1,
    // RAM that firmware keeps: the ACPI tables and ACPI NVS.
    OSFIRMWAREMEMORYENTRY_FIRMWARE = 2,
    // Reserved by firmware. This can be RAM or device registers.
    OSFIRMWAREMEMORYENTRY_RESERVED = 3
};

/**
 * The answer of FirmwareMemoryQuery: the part of one memory map entry that
 * lies in the range that was asked for.
 */
typedef struct OSFirmwareMemoryEntry {
    uint64_t Base;
    uint64_t Length;
    // enum OSFirmwareMemoryEntryType
    uint32_t Type;
    // Always 0.
    uint32_t Reserved;
} OSFirmwareMemoryEntry_t;

/**
 * What a FirmwareDmaQuery call asks about (docs/acpi-device-bus-design.md,
 * D11). The kernel answers from the firmware tables (IORT, VIOT, DMAR, IVRS)
 * and the state of the IOMMU units, never from AML.
 */
enum OSFirmwareDmaQueryKind {
    // All devices below the PCI root of one segment. Segment is used.
    OSFIRMWAREDMA_PCI_SEGMENT = 1,
    // One ACPI namespace device, such as an IORT named component. Path is
    // used. Short name segments may be written with or without their '_'
    // padding ("\_SB.USB3" or "\_SB_.USB3").
    OSFIRMWAREDMA_ACPI_PATH   = 2
};

// Bytes in OSFirmwareDmaQuery_t.Path, the NUL included.
#define OSFIRMWAREDMA_PATH_LENGTH 128

/**
 * The question of one FirmwareDmaQuery call. Kind is an enum
 * OSFirmwareDmaQueryKind. Segment must be 0 when Kind is
 * OSFIRMWAREDMA_ACPI_PATH. Path must hold a NUL within its
 * OSFIRMWAREDMA_PATH_LENGTH bytes when Kind is OSFIRMWAREDMA_ACPI_PATH, and
 * is ignored otherwise.
 */
typedef struct OSFirmwareDmaQuery {
    uint32_t Kind;
    uint32_t Segment;
    char     Path[OSFIRMWAREDMA_PATH_LENGTH];
} OSFirmwareDmaQuery_t;

/**
 * The answer of FirmwareDmaQuery: what the firmware tables say about the DMA
 * of the device or PCI root.
 *
 * Status is an oserr_t. OS_EOK means the tables give a route, and Flags then
 * holds ACPI_PCI_DMA_DIRECT (devices use physical addresses up to
 * AddressLimit) or ACPI_PCI_DMA_TRANSLATED (the DMA passes an IOMMU unit that
 * the kernel starts, and a translated DMA domain is needed). Any other value
 * says why there is no route: OS_ENOENT when the tables do not name the
 * device, OS_ENOTSUPPORTED when they describe a route Vali can't use. Flags,
 * TableCoherent and AddressLimit are 0 then.
 *
 * TableCoherent is 1 when the tables say the DMA is cache coherent (the CCA
 * of the IORT node, always 1 on x86). The caller compares it with the _CCA
 * that AML gives for the device. AddressLimit is the highest address a device
 * can reach, inclusive. Reserved is 0. The layout is the same on every
 * architecture.
 */
typedef struct OSFirmwareDmaRoute {
    uint32_t Status;
    uint32_t Flags;
    uint32_t TableCoherent;
    uint32_t Reserved;
    uint64_t AddressLimit;
} OSFirmwareDmaRoute_t;

#endif //!__OS_TYPES_FIRMWARE_H__
