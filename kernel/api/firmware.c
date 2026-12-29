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
 * The firmware memory system calls (FirmwareMemoryMap, FirmwareMemoryUnmap,
 * FirmwareMemoryQuery).
 * deviced runs ACPICA, which reads the ACPI tables from physical memory and
 * lets AML read and write physical memory through SystemMemory operation
 * regions. These calls map such memory into the caller
 * (docs/acpi-device-bus-design.md, D5).
 *
 * FirmwareMemoryQuery lists the memory map that the loader got from firmware,
 * one entry for each call. deviced keeps new PCI addresses out of these entries
 * (docs/pci-bar-assignment-design.md, M5).
 *
 * FirmwareDmaQuery answers what the firmware tables say about the DMA of a
 * PCI root or of an ACPI namespace device (D11). deviced combines it with the
 * _CCA object that AML gives.
 *
 * FirmwareSleepValuesSet takes the SLP_TYP values of \_S5 that deviced reads
 * from AML, for the kernel's last step of power-off (D9).
 *
 * The kernel decides the memory type, never the caller. ArchFirmwareClassifyMemory
 * tells what the range holds and how the kernel and firmware already map it.
 * Device registers get a Device mapping, and firmware RAM (ACPI tables, ACPI
 * NVS, Reserved RAM) gets the cache setting firmware uses for it. RAM of the
 * kernel is refused.
 */

#define __MODULE "SCIF"
//#define __TRACE

#include <arch/cpu.h>
#include <arch/firmware.h>
#include <arch/iommu.h>
#include <arch/mmu.h>
#include <capabilities.h>
#include <debug.h>
#include <limits.h>
#include <memoryspace.h>
#include <os/types/firmware.h>
#include <threading.h>
#include <firmware/acpi/path.h>
#include <dma/iommu.h>
#include <vboot/vboot.h>
#ifdef __OSCONFIG_ACPI_SUPPORT
#include <firmware/acpi/sleep.h>
#endif

static const char*
__ClassName(
    _In_ enum FirmwareMemoryClass memoryClass)
{
    switch (memoryClass) {
        case FirmwareMemoryClassDevice:      return "device registers";
        case FirmwareMemoryClassFirmwareRam: return "firmware RAM";
        case FirmwareMemoryClassKernelRam:   return "kernel RAM";
    }
    return "unknown";
}

/**
 * @brief Gives the memory kind the caller sees for the mapping flags the
 * classifier picked.
 */
static enum OSFirmwareMemoryKind
__KindFromFlags(
    _In_ unsigned int mappingFlags)
{
    if (mappingFlags & MAPPING_DEVICE) {
        return OSFIRMWAREMEMORY_DEVICE;
    }
    if (mappingFlags & MAPPING_NOCACHE) {
        return OSFIRMWAREMEMORY_UNCACHED;
    }
    return OSFIRMWAREMEMORY_CACHED;
}

/**
 * @brief Logs why FirmwareMemoryMap refused a range.
 *
 * Writes one warning with the range, the thread and memory space that asked,
 * and the answer of ArchFirmwareClassifyMemory. When a memory map entry
 * decided the answer, its type (enum VBootMemoryType) and attribute bits
 * (VBOOT_MEMORY_*) are printed too. ACPICA only reports that a mapping
 * failed, so this line is the only place that says why.
 *
 * @param physical       First byte the caller asked for.
 * @param length         Length the caller asked for.
 * @param status         Result of ArchFirmwareClassifyMemory.
 * @param classification Its answer. Only the entry fields are valid when
 *                       status is not OS_EOK.
 */
static void
__WarnRefused(
    _In_ uint64_t                                   physical,
    _In_ size_t                                     length,
    _In_ oserr_t                                    status,
    _In_ const FirmwareMemoryClassification_t* classification)
{
    Thread_t*   thread = ThreadCurrentForCore(ArchProcessorCoreId());
    const char* answer = status == OS_EOK ? __ClassName(classification->Class) : "refused";

    if (classification->Listing == FirmwareMemoryVisibilityMemoryMap) {
        WARNING("FirmwareMemoryMap: refused 0x%llx (0x%llx bytes) for thread %s (%u) of memory space %u, "
                "the range is %s (%u), memory map entry at 0x%llx type %u attributes 0x%llx",
                physical, (unsigned long long)length, ThreadName(thread), ThreadHandle(thread),
                GetCurrentMemorySpaceHandle(), answer, status, classification->EntryAddress,
                classification->EntryType, classification->EntryAttributes);
        return;
    }
    WARNING("FirmwareMemoryMap: refused 0x%llx (0x%llx bytes) for thread %s (%u) of memory space %u, "
            "the range is %s (%u), not in the memory map",
            physical, (unsigned long long)length, ThreadName(thread), ThreadHandle(thread),
            GetCurrentMemorySpaceHandle(), answer, status);
}

/**
 * @brief Logs a mapping that FirmwareMemoryMap made.
 *
 * Device registers are logged at debug level. There are few of them, and the
 * line shows which registers AML uses. Firmware RAM is logged with TRACE, as
 * ACPICA maps its tables again every time it loads a new table. That is
 * several hundred lines during boot. TRACE prints only when __TRACE is
 * defined in this file and the kernel is built with VALI_ENABLE_KERNEL_TRACE.
 *
 * @param physical    First byte the caller asked for.
 * @param length      Length the caller asked for.
 * @param memoryClass Class that ArchFirmwareClassifyMemory gave the range.
 * @param address     Address of physical in the caller's memory space.
 */
static void
__LogMapped(
    _In_ uint64_t                 physical,
    _In_ size_t                   length,
    _In_ enum FirmwareMemoryClass memoryClass,
    _In_ vaddr_t                  address)
{
    if (memoryClass == FirmwareMemoryClassFirmwareRam) {
        TRACE("FirmwareMemoryMap: 0x%llx (0x%llx bytes) is %s, mapped at 0x%llx",
              physical, (unsigned long long)length, __ClassName(memoryClass),
              (unsigned long long)address);
        return;
    }
    DEBUG("FirmwareMemoryMap: 0x%llx (0x%llx bytes) is %s, mapped at 0x%llx",
          physical, (unsigned long long)length, __ClassName(memoryClass),
          (unsigned long long)address);
}

/**
 * @brief Maps a physical range into the current memory space with the memory
 * type the classifier picks.
 *
 * The whole pages of the range are classified and mapped. RAM of the kernel
 * is refused, and so is any range the classifier refuses. The pages are
 * mapped PERSISTENT, so removing the mapping never frees them.
 *
 * @param physical   First byte of the range. Does not need to be page aligned.
 * @param length     Number of bytes.
 * @param mappingOut Receives the address of physical itself, the length and
 *                   the memory kind. Untouched on failure.
 * @return OS_EOK. OS_EINVALPARAMS for an empty range, a range that does not
 *         fit the physical address type of this architecture or wraps
 *         around, or one with more pages than the page walkers can count.
 *         OS_EPERMISSIONS for RAM of the kernel. The error of the classifier
 *         when it refuses the range, or of MemorySpaceMap.
 */
static oserr_t
__MapFirmwareMemory(
    _In_  uint64_t                   physical,
    _In_  size_t                     length,
    _Out_ OSFirmwareMemoryMapping_t* mappingOut)
{
    FirmwareMemoryClassification_t classification = { 0 };
    size_t                              pageSize = GetMemorySpacePageSize();
    size_t                              offset;
    size_t                              mappedLength;
    uint64_t                            pageStart;
    vaddr_t                             address;
    oserr_t                             status;

    // Check the range before it is rounded out to whole pages. It must hold
    // at least one byte and must fit the physical address type of this
    // architecture without wrapping. On i386 that type is 32 bits wide, so a
    // higher address is refused instead of being cut down to another range.
    // A range whose last byte fits also has room for the rest of its last
    // page.
    if (length == 0 || physical > (paddr_t)-1 || length - 1 > (paddr_t)-1 - physical) {
        return OS_EINVALPARAMS;
    }
    offset = (size_t)(physical % pageSize);
    if (length > SIZE_MAX - offset - (pageSize - 1)) {
        return OS_EINVALPARAMS;
    }
    mappedLength = (length + offset + pageSize - 1) & ~(pageSize - 1);
    pageStart = physical - offset;

    // The page walkers use a signed page count.
    if (mappedLength / pageSize > INT_MAX) {
        return OS_EINVALPARAMS;
    }

    status = ArchFirmwareClassifyMemory(pageStart, mappedLength, &classification);
    if (status != OS_EOK) {
        __WarnRefused(physical, length, status, &classification);
        return status;
    }
    if (classification.Class == FirmwareMemoryClassKernelRam) {
        __WarnRefused(physical, length, status, &classification);
        return OS_EPERMISSIONS;
    }

    status = MemorySpaceMap(
        GetCurrentMemorySpace(),
        &(struct MemorySpaceMapOptions) {
            .PhysicalStart = (paddr_t)pageStart,
            .Length = mappedLength,
            .Flags = MAPPING_COMMIT | MAPPING_USERSPACE | MAPPING_PERSISTENT | classification.MappingFlags,
            .PlacementFlags = MAPPING_PHYSICAL_CONTIGUOUS | MAPPING_VIRTUAL_PROCESS
        },
        &address
    );
    if (status != OS_EOK) {
        ERROR("FirmwareMemoryMap: mapping 0x%llx (0x%llx bytes) failed: %u",
              physical, (unsigned long long)length, status);
        return status;
    }

    __LogMapped(physical, length, classification.Class, address + offset);
    mappingOut->Address = (void*)(address + offset);
    mappingOut->Length  = length;
    mappingOut->Kind    = (uint32_t)__KindFromFlags(classification.MappingFlags);
    return OS_EOK;
}

oserr_t
ScFirmwareMemoryMap(
    _In_  const OSFirmwareMemoryRequest_t* userRequest,
    _Out_ OSFirmwareMemoryMapping_t*       userMapping)
{
    OSFirmwareMemoryRequest_t request;
    OSFirmwareMemoryMapping_t mapping = { 0 };
    size_t                    pageSize = GetMemorySpacePageSize();
    size_t                    offset;
    oserr_t                   status;
    oserr_t                   unmapStatus;

    if (userRequest == NULL || userMapping == NULL) {
        return OS_EINVALPARAMS;
    }

    // CapabilityVerify logs the missing capability.
    status = CapabilityVerify(CAPABILITY_FIRMWARE_ACCESS);
    if (status != OS_EOK) {
        return status;
    }

    // Copy the request once, so the range that is checked is the range that
    // is mapped, even if the caller changes it meanwhile.
    status = MemorySpaceCopyFromUser(&request, userRequest, sizeof(OSFirmwareMemoryRequest_t));
    if (status != OS_EOK) {
        return status;
    }

    status = __MapFirmwareMemory(request.Physical, request.Length, &mapping);
    if (status != OS_EOK) {
        return status;
    }

    status = MemorySpaceCopyToUser(userMapping, &mapping, sizeof(OSFirmwareMemoryMapping_t));
    if (status != OS_EOK) {
        // The caller never learns the address, so remove the mapping again.
        // The pages are PERSISTENT, so this frees no RAM.
        offset = (uintptr_t)mapping.Address % pageSize;
        unmapStatus = MemorySpaceUnmap(
            GetCurrentMemorySpace(),
            (uintptr_t)mapping.Address - offset,
            (mapping.Length + offset + pageSize - 1) & ~(pageSize - 1)
        );
        if (unmapStatus != OS_EOK) {
            ERROR("FirmwareMemoryMap: removing the mapping at 0x%llx failed: %u",
                  (unsigned long long)(uintptr_t)mapping.Address, unmapStatus);
        }
        return status;
    }
    return OS_EOK;
}

oserr_t
ScFirmwareMemoryUnmap(
    _In_ void*  address,
    _In_ size_t length)
{
    uintptr_t    userAddress = (uintptr_t)address;
    size_t       pageSize = GetMemorySpacePageSize();
    size_t       offset = userAddress % pageSize;
    size_t       mappedLength;
    unsigned int attributes;
    oserr_t      status;

    if (address == NULL || length == 0 || length > SIZE_MAX - offset - (pageSize - 1)) {
        return OS_EINVALPARAMS;
    }

    // CapabilityVerify logs the missing capability.
    status = CapabilityVerify(CAPABILITY_FIRMWARE_ACCESS);
    if (status != OS_EOK) {
        return status;
    }

    // Only userspace addresses can be given back, never kernel mappings.
    mappedLength = (length + offset + pageSize - 1) & ~(pageSize - 1);
    if (!MemorySpaceIsUserRange(userAddress - offset, mappedLength)) {
        return OS_EINVALPARAMS;
    }

    // Every page must be a committed, PERSISTENT userspace mapping, as
    // FirmwareMemoryMap makes them. Unmapping any other memory here would free
    // its pages, which is what MemoryFree is for.
    for (size_t current = 0; current < mappedLength; current += pageSize) {
        status = GetMemorySpaceAttributes(
            GetCurrentMemorySpace(),
            userAddress - offset + current,
            pageSize,
            &attributes
        );
        if (status != OS_EOK) {
            return OS_EINVALPARAMS;
        }
        if ((attributes & (MAPPING_COMMIT | MAPPING_USERSPACE | MAPPING_PERSISTENT)) !=
            (MAPPING_COMMIT | MAPPING_USERSPACE | MAPPING_PERSISTENT)) {
            return OS_EINVALPARAMS;
        }
    }

    status = MemorySpaceUnmap(GetCurrentMemorySpace(), userAddress - offset, mappedLength);
    if (status != OS_EOK) {
        ERROR("FirmwareMemoryUnmap: unmapping 0x%llx (0x%llx bytes) failed: %u",
              (unsigned long long)userAddress, (unsigned long long)length, status);
    }
    return status;
}

/**
 * @brief Gives the type the caller sees for a memory map entry. A type the
 * kernel does not know is reported as RAM, which nobody may place registers
 * over.
 */
static enum OSFirmwareMemoryEntryType
__EntryTypeFromBootType(
    _In_ unsigned int bootType)
{
    switch (bootType) {
        case VBootMemoryType_Reserved:
            return OSFIRMWAREMEMORYENTRY_RESERVED;
        case VBootMemoryType_ACPI:
        case VBootMemoryType_NVS:
            return OSFIRMWAREMEMORYENTRY_FIRMWARE;
        default:
            return OSFIRMWAREMEMORYENTRY_RAM;
    }
}

oserr_t
ScFirmwareMemoryQuery(
    _In_  const OSFirmwareMemoryRange_t* userRange,
    _Out_ OSFirmwareMemoryEntry_t*       userEntry)
{
    OSFirmwareMemoryRange_t    range;
    OSFirmwareMemoryEntry_t    result = { 0 };
    FirmwareMemoryEntry_t entry;
    oserr_t                    status;

    if (userRange == NULL || userEntry == NULL) {
        return OS_EINVALPARAMS;
    }

    // CapabilityVerify logs the missing capability.
    status = CapabilityVerify(CAPABILITY_FIRMWARE_ACCESS);
    if (status != OS_EOK) {
        return status;
    }

    // The range is copied once, so the range that is checked is the range that
    // is searched, even if the caller changes it meanwhile.
    status = MemorySpaceCopyFromUser(&range, userRange, sizeof(OSFirmwareMemoryRange_t));
    if (status != OS_EOK) {
        return status;
    }

    // The range may end at the last 64-bit address, but not pass it.
    if (range.Length == 0 || range.Length - 1 > UINT64_MAX - range.Base) {
        return OS_EINVALPARAMS;
    }

    // A range without entries is a normal answer and is not logged. The kernel
    // logged at boot when it could not keep the whole map.
    status = ArchFirmwareFindMemoryEntry(range.Base, range.Base + range.Length - 1, &entry);
    if (status != OS_EOK) {
        return status;
    }

    // The entry is cut to the range, so its length fits like that of the range.
    result.Base = entry.Base;
    result.Length = entry.Last - entry.Base + 1;
    result.Type = (uint32_t)__EntryTypeFromBootType(entry.Type);
    return MemorySpaceCopyToUser(userEntry, &result, sizeof(OSFirmwareMemoryEntry_t));
}

/**
 * @brief Checks one copied FirmwareDmaQuery request and pads its path.
 *
 * @param query    The request, copied from the caller.
 * @param pathOut  Receives the padded path for OSFIRMWAREDMA_ACPI_PATH.
 *                 Must hold ACPI_PATH_NORMALIZED_MAX bytes.
 * @return OS_EOK, or OS_EINVALPARAMS for an unknown kind, a segment that is
 *         not 16 bits, a segment set on a path query, or a path that is not a
 *         valid absolute path.
 */
static oserr_t
__CheckDmaQuery(
    _In_  const OSFirmwareDmaQuery_t* query,
    _Out_ char*                       pathOut)
{
    oserr_t status;

    if (query->Kind == OSFIRMWAREDMA_PCI_SEGMENT) {
        if (query->Segment > UINT16_MAX) {
            return OS_EINVALPARAMS;
        }
        return OS_EOK;
    }

    if (query->Kind != OSFIRMWAREDMA_ACPI_PATH || query->Segment != 0) {
        return OS_EINVALPARAMS;
    }

    // The path is read from the copy, and must end within its field.
    status = AcpiPathNormalize(query->Path, sizeof(query->Path), pathOut, ACPI_PATH_NORMALIZED_MAX);
    if (status != OS_EOK) {
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

oserr_t
ScFirmwareDmaQuery(
    _In_  const OSFirmwareDmaQuery_t* userQuery,
    _Out_ OSFirmwareDmaRoute_t*       userRoute)
{
    OSFirmwareDmaQuery_t query;
    OSFirmwareDmaRoute_t route = { 0 };
    char                 path[ACPI_PATH_NORMALIZED_MAX];
    oserr_t              status;

    if (userQuery == NULL || userRoute == NULL) {
        return OS_EINVALPARAMS;
    }

    // CapabilityVerify logs the missing capability.
    status = CapabilityVerify(CAPABILITY_FIRMWARE_ACCESS);
    if (status != OS_EOK) {
        return status;
    }

    // The request is copied once, so the query that is checked is the query
    // that is answered, even if the caller changes it meanwhile.
    status = MemorySpaceCopyFromUser(&query, userQuery, sizeof(OSFirmwareDmaQuery_t));
    if (status != OS_EOK) {
        return status;
    }

    status = __CheckDmaQuery(&query, &path[0]);
    if (status != OS_EOK) {
        return status;
    }

    if (query.Kind == OSFIRMWAREDMA_ACPI_PATH) {
        status = ArchIommuResolveAcpiDevice(&path[0], &route);
    } else {
#ifdef __OSCONFIG_ACPI_SUPPORT
        status = ArchAcpiGetPciSegmentDma(query.Segment, &route);
#else
        // Without ACPI there are no ACPI PCI roots to ask about.
        status = OS_ENOTSUPPORTED;
#endif
    }
    if (status != OS_EOK) {
        ERROR("FirmwareDmaQuery: answering a query of kind %u failed: %u", query.Kind, status);
        return status;
    }

    // The route was zeroed, so unused bytes never leak kernel stack data.
    return MemorySpaceCopyToUser(userRoute, &route, sizeof(OSFirmwareDmaRoute_t));
}

oserr_t
ScFirmwareSleepValuesSet(
    _In_ uint32_t sleepState,
    _In_ uint8_t  sleepTypeA,
    _In_ uint8_t  sleepTypeB)
{
    oserr_t status;

    // CapabilityVerify logs the missing capability.
    status = CapabilityVerify(CAPABILITY_FIRMWARE_ACCESS);
    if (status != OS_EOK) {
        return status;
    }

#ifdef __OSCONFIG_ACPI_SUPPORT
    // Only S5 is accepted, and only once. A second call keeps the values of
    // the first, so a restarted deviced can't change what power-off writes.
    status = AcpiSleepValuesSet(sleepState, sleepTypeA, sleepTypeB);
    if (status == OS_EEXISTS) {
        WARNING("FirmwareSleepValuesSet: the S5 values are set already, SLP_TYPa 0x%x, SLP_TYPb 0x%x are ignored",
                sleepTypeA, sleepTypeB);
        return status;
    }
    if (status != OS_EOK) {
        ERROR("FirmwareSleepValuesSet: refused sleep state %u with SLP_TYPa 0x%x, SLP_TYPb 0x%x: %u",
              sleepState, sleepTypeA, sleepTypeB, status);
        return status;
    }
    DEBUG("FirmwareSleepValuesSet: S5 uses SLP_TYPa 0x%x, SLP_TYPb 0x%x", sleepTypeA, sleepTypeB);
    return OS_EOK;
#else
    // Without ACPI there are no sleep registers to write.
    _CRT_UNUSED(sleepState);
    _CRT_UNUSED(sleepTypeA);
    _CRT_UNUSED(sleepTypeB);
    return OS_ENOTSUPPORTED;
#endif
}
