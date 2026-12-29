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
 * Firmware Interface
 * - Firmware memory map classification and lookup, ACPI hooks, and Device Tree
 *   discovery.
 */

#ifndef __VALI_ARCH_FIRMWARE_H__
#define __VALI_ARCH_FIRMWARE_H__

#include <os/osdefs.h>
#include <os/types/firmware.h>

DECL_STRUCT(DeviceTree);

/**
 * @brief What a physical range holds, as reported by ArchFirmwareClassifyMemory.
 */
enum FirmwareMemoryClass {
    // Device registers, or a range not listed by any memory map entry.
    FirmwareMemoryClassDevice,
    // RAM kept by firmware and potentially shared with AML: ACPI tables, ACPI
    // NVS, and Reserved entries that allow caching.
    FirmwareMemoryClassFirmwareRam,
    // RAM used or allocated by the kernel: free RAM, the device pool, and RAM
    // holding the kernel or loader data.
    FirmwareMemoryClassKernelRam
};

/**
 * @brief Tells whether a memory map entry decided a range's classification.
 */
enum FirmwareMemoryVisibility {
    // No entry lists the range, or the architecture keeps no memory map.
    FirmwareMemoryVisibilityNone,
    // EntryAddress, EntryType, and EntryAttributes describe the entry.
    FirmwareMemoryVisibilityMemoryMap
};

/**
 * @brief Result of ArchFirmwareClassifyMemory for one physical range.
 *
 * Class and MappingFlags hold the classification. The entry fields identify the
 * deciding memory map entry so callers can log it when rejecting a range. When
 * the hook refuses a range, it still populates the entry fields with the piece
 * that caused the refusal.
 */
typedef struct FirmwareMemoryClassification {
    enum FirmwareMemoryClass      Class;
    // Cache and device flags required for mapping the range: 0 (cached Normal),
    // MAPPING_NOCACHE (uncached Normal), or MAPPING_DEVICE | MAPPING_NOCACHE.
    unsigned int                  MappingFlags;
    enum FirmwareMemoryVisibility Listing;
    // Physical start of the piece of the range held by the entry.
    uint64_t                      EntryAddress;
    // enum VBootMemoryType of the entry.
    unsigned int                  EntryType;
    // VBOOT_MEMORY_* attribute bits of the entry.
    uint64_t                      EntryAttributes;
} FirmwareMemoryClassification_t;

/**
 * @brief One entry of the firmware memory map, as reported by
 * ArchFirmwareFindMemoryEntry.
 */
typedef struct FirmwareMemoryEntry {
    // Physical address of the first byte.
    uint64_t     Base;
    // Physical address of the last byte (inclusive).
    uint64_t     Last;
    // enum VBootMemoryType of the entry.
    unsigned int Type;
} FirmwareMemoryEntry_t;

/**
 * @brief Determines what a physical range holds and how it must be mapped.
 *
 * Callers:
 * - FirmwareMemoryMap maps a range with MappingFlags and refuses
 *   FirmwareMemoryClassKernelRam.
 * - RegisterSystemDeviceIo refuses ranges that are not FirmwareMemoryClassDevice.
 *
 * On architectures where mismatched cache attributes can return stale data,
 * MappingFlags matches existing kernel/firmware attributes, and ambiguous
 * ranges are refused. A range mixing incompatible memory types (RAM and device
 * registers) is refused. A RAM range that partially overlaps
 * FirmwareMemoryClassKernelRam is reported as FirmwareMemoryClassKernelRam.
 *
 * Memory initialization must have completed. The range must be non-empty, page
 * aligned, and already checked for overflow by the caller.
 *
 * @param physical          Physical address of the first page.
 * @param length            Number of bytes (a multiple of the page size).
 * @param classificationOut Receives the classification. On refusal, only
 *                          Listing and the entry fields are populated.
 * @return OS_EOK on success, or an error if the range cannot be mapped safely.
 *         A refusal from the memory map logs one warning.
 */
KERNELAPI oserr_t KERNELABI
ArchFirmwareClassifyMemory(
    _In_  uint64_t                        physical,
    _In_  size_t                          length,
    _Out_ FirmwareMemoryClassification_t* classificationOut);

/**
 * @brief Finds the firmware memory map entry with the lowest address in a
 * physical range.
 *
 * Only the portion of the entry inside [base, last] is reported. To iterate
 * through a range, call again with base set to entry.Last + 1.
 *
 * The result must be complete. An architecture that could not keep the entire
 * map must return OS_EINCOMPLETE instead of answering from a partial map.
 *
 * @param base     Physical address of the first byte.
 * @param last     Physical address of the last byte (must be >= base).
 * @param entryOut Receives the entry. Unchanged on failure.
 * @return OS_EOK when an entry is found, OS_ENOENT when none lies in the range,
 *         OS_EINCOMPLETE when the map was truncated, or OS_ENOTSUPPORTED when
 *         no map is available.
 */
KERNELAPI oserr_t KERNELABI
ArchFirmwareFindMemoryEntry(
    _In_  uint64_t               base,
    _In_  uint64_t               last,
    _Out_ FirmwareMemoryEntry_t* entryOut);

/**
 * @brief Reads ACPI tables needed to configure this architecture's platform.
 *
 * Memory allocation and mapping must be ready, and AcpiInitializeEarly must
 * have parsed the tables with the kernel table reader. Uses AcpiTableFind and
 * publishes only validated platform descriptions. Must not load AML.
 *
 * @return OS_EOK when platform discovery succeeds, or an error to handle
 *         before starting devices. Failure does not disable the table manager.
 */
KERNELAPI oserr_t KERNELABI
ArchAcpiInitialize(void);

/**
 * @brief Searches architecture-defined locations for the RSDP when the loader
 * did not supply one through UEFI configuration tables.
 *
 * x86 scans the first KiB of the EBDA and 0xE0000..0xFFFFF in 16-byte steps.
 * AArch64 only receives the RSDP through UEFI and has nothing to search.
 *
 * Called once by AcpiTablesInitialize before secondary CPUs start. Maps and
 * unmaps candidate regions using AcpiTableMapPhysical.
 *
 * @param physicalOut Receives the physical address of the RSDP.
 * @return OS_EOK when found, OS_ENOENT when absent, or a mapping error.
 */
KERNELAPI oserr_t KERNELABI
ArchAcpiSearchRootPointer(
    _Out_ uint64_t* physicalOut);

/**
 * @brief Reports what firmware tables say about DMA for a PCI root segment
 * (docs/acpi-device-bus-design.md, D11). Called by FirmwareDmaQuery.
 *
 * Reads only firmware tables and IOMMU unit state, never AML. AArch64 refuses
 * systems with VIOT, checks IORT for direct DMA, and falls back to translated
 * DMA through a kernel-started SMMU unit. x86 always reports coherent DMA and
 * inspects Intel VT-d units when built with VALI_X86_IOMMU.
 *
 * @param segment  PCI segment group.
 * @param routeOut Receives the answer. Status holds OS_EOK or the refusal reason.
 * @return OS_EOK when routeOut was written, or OS_EINVALPARAMS if NULL.
 */
KERNELAPI oserr_t KERNELABI
ArchAcpiGetPciSegmentDma(
    _In_  uint32_t              segment,
    _Out_ OSFirmwareDmaRoute_t* routeOut);

/**
 * @brief Discovers and registers platform components from a validated DTB.
 *
 * @param tree Pointer to the validated device tree blob.
 * @return OS_EOK on success, or an error on failure.
 */
KERNELAPI oserr_t KERNELABI
ArchDeviceTreeInitialize(
    _In_ const DeviceTree_t* tree);

#endif //!__VALI_ARCH_FIRMWARE_H__
