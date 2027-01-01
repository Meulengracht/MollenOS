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
 * x86 IOMMU units in normal boots (<x86/iommu-units.h>). Keeps the decoded DMAR table,
 * applies the start rules to every unit, and adds the units of the segments
 * that pass to the shared boot unit list (memory/dma/iommu/boot-units.c),
 * which starts, polls and stops them. For each unit of the table it keeps the
 * index the list gave it, or the reason why it was not added.
 */

#define __MODULE "X86IOMMU"

#include <arch/firmware.h>
#include <arch/mmu.h>
#include <debug.h>
#include <dma/iommu/backend.h>
#include <dma/iommu/boot-units.h>
#include <os/types/acpi_pci.h>
#include <string.h>
#include <x86/iommu-units.h>

#include "dmar.h"
#include <x86/vtd.h>

// Stands for "no unit" where an index into the decoded table is expected.
#define __NO_UNIT UINT32_MAX

// A path byte of a requester holds the PCI device number in bits 7:3 and the
// function number in bits 2:0.
#define __PATH_DEVICE_SHIFT  3U
#define __PATH_FUNCTION_MASK 0x07U

// A requester ID holds the PCI bus number in bits 15:8 and the path byte of the
// function on that bus in bits 7:0.
#define __REQUESTER_BUS_SHIFT 8U

// A reserved memory entry of the table names memory that firmware set aside and
// the devices that keep using it after boot. With 1, a unit with such an entry
// may be started when the memory can be mapped for its devices. With 0, any
// such entry keeps the unit from being started.
#if defined(VALI_X86_IOMMU_RESERVED_MEMORY)
#define __MAP_RESERVED_MEMORY 1
#else
#define __MAP_RESERVED_MEMORY 0
#endif

// What discovery decided about one unit of the decoded table.
enum __UnitResult {
    __UnitNotChecked = 0,   // Discovery has not looked at the unit yet.
    __UnitCreated,          // Every start rule holds. The segment is not decided yet.
    __UnitAdded,            // The unit is in the boot unit list.
    __UnitUnreadable,       // Its registers can't be read.
    __UnitTranslating,      // Firmware left translation on.
    __UnitInUse,            // Firmware left something other than translation on.
    __UnitEntriesFailed,    // Its entries in the decoded table can't be counted.
    __UnitReservedMemory,   // A reserved memory entry names a device behind it.
    __UnitNamespaceDevice,  // It has an entry for an ACPI namespace device.
    __UnitCreateFailed,     // VTDUnitCreate refused it.
    __UnitReservedFailed,   // A reserved memory entry can't be checked.
    __UnitReservedLimit,    // A reserved memory range lies above its limits.
    __UnitReservedAddress,  // A reserved memory range holds addresses it never translates.
    __UnitReservedRam,      // A reserved memory range holds RAM that the kernel uses.
    __UnitSegmentKeptBack,  // Another unit of its segment may not be started.
    __UnitAddFailed         // The boot unit list refused it.
};

/**
 * @brief What discovery keeps for one unit of the decoded table.
 *
 * ReadStatus is the result of reading its registers, and Firmware is what they
 * showed: what firmware left running and what the unit can do. Firmware stays
 * cleared for a unit whose registers can't be read. Its State is then
 * VTDFirmwareIdle, so such a unit does not count as translating. Its Result
 * keeps it from being started. NamespaceDevices is the number of its device
 * entries that name an ACPI namespace device. Unit is the created unit, or
 * NULL. BootIndex is the index in the shared boot unit list and is only valid
 * while Result is __UnitAdded.
 */
typedef struct __UnitRecord {
    enum __UnitResult   Result;
    oserr_t             ReadStatus;
    VTDFirmwareReport_t Firmware;
    uint32_t            NamespaceDevices;
    VTDUnit_t*          Unit;
    uint32_t            BootIndex;
} __UnitRecord_t;

/**
 * @brief The functions behind one unit that firmware still uses.
 *
 * RequesterIDs holds Count requester IDs, each of them once. LeftOut is the
 * number of device entries that named another function when the list was full.
 */
typedef struct __FirmwareFunctions {
    uint16_t RequesterIDs[VTD_MAX_PASS_THROUGH];
    uint32_t Count;
    uint32_t LeftOut;
} __FirmwareFunctions_t;

// The decoded DMAR table, and one record for each unit in it at the same
// index. Discovery writes both on the boot core before secondary cores and
// userspace run, and they do not change after that, so they need no lock. The
// catalogue is too large for a kernel stack.
static X86DmarCatalogue_t g_catalogue;
static __UnitRecord_t     g_units[X86_DMAR_MAX_UNITS];

// Every unit of the table must fit in the shared boot unit list.
_Static_assert(X86_DMAR_MAX_UNITS <= DMA_IOMMU_MAX_UNITS,
               "the boot unit list must be able to hold every x86 IOMMU unit");

// The VT-d calls that the shared boot unit list makes for each unit.
static oserr_t
__StartVTD(
    _In_ void* unit)
{
    return VTDUnitStart(unit);
}

static oserr_t
__PollVTD(
    _In_  void*                 unit,
    _Out_ struct DMAIOMMUFault* faults,
    _In_  uint32_t              capacity,
    _Out_ uint32_t*             countOut)
{
    return VTDUnitPoll(unit, faults, capacity, countOut);
}

static struct DMAIOMMUUnit*
__GetVTDBackend(
    _In_ void* unit)
{
    return VTDUnitGetBackend(unit);
}

static oserr_t
__StopVTD(
    _In_ void* unit)
{
    return VTDUnitStop(unit);
}

static const DMAIOMMUBootUnitOps_t g_vtdBootOps = {
    .Start      = __StartVTD,
    .Poll       = __PollVTD,
    .GetBackend = __GetVTDBackend,
    .Stop       = __StopVTD
};

// Returns the rule that kept a unit from being started, for the log.
static const char*
__ResultText(
    _In_ enum __UnitResult result)
{
    switch (result) {
        case __UnitNotChecked:      return "it was not checked";
        case __UnitCreated:         return "its segment was not decided";
        case __UnitAdded:           return "it waits to be started";
        case __UnitUnreadable:      return "its registers can't be read";
        case __UnitTranslating:     return "firmware left translation on";
        case __UnitInUse:           return "firmware left its queue, interrupt remapping or protected memory on";
        case __UnitEntriesFailed:   return "its entries in the DMAR table can't be counted";
        case __UnitReservedMemory:  return "a reserved memory entry names a device behind it";
        case __UnitNamespaceDevice: return "it serves an ACPI namespace device";
        case __UnitCreateFailed:    return "the VT-d backend refused it";
        case __UnitReservedFailed:  return "a reserved memory entry can't be checked";
        case __UnitReservedLimit:   return "it can't reach the memory of a reserved memory entry";
        case __UnitReservedAddress: return "a reserved memory entry holds addresses that it never translates";
        case __UnitReservedRam:     return "a reserved memory entry holds RAM that the kernel uses";
        case __UnitSegmentKeptBack: return "another unit of its segment can't be started";
        case __UnitAddFailed:       return "the boot unit list refused it";
    }
    return "unknown";
}

// Frees a unit that will not be started. It has only read registers so far, so
// the hardware stays as firmware set it up and no register is written.
static void
__DestroyUnit(
    _In_ uint32_t unitIndex)
{
    oserr_t status;

    status = VTDUnitDestroy(&g_units[unitIndex].Unit);
    if (status != OS_EOK) {
        ERROR("__DestroyUnit: freeing the unit at %llx failed: %u",
              (unsigned long long)g_catalogue.Units[unitIndex].RegisterBase, status);
    }
}

// Checks that a created unit can map the range of a reserved memory entry at
// device addresses equal to its physical addresses. An address above a limit
// can't be mapped at all.
static enum __UnitResult
__CheckReservedLimits(
    _In_ uint32_t                       unitIndex,
    _In_ const X86DmarReservedMemory_t* memory)
{
    DMAIOMMUUnit_t* backend = VTDUnitGetBackend(g_units[unitIndex].Unit);
    uint64_t        registerBase = g_catalogue.Units[unitIndex].RegisterBase;
    uint64_t        addressLimit;
    uint64_t        physicalLimit;
    oserr_t         status;

    status = DMAIOMMUUnitGetAddressLimit(backend, &addressLimit);
    if (status != OS_EOK) {
        ERROR("__CheckReservedLimits: reading the address limit of the unit at %llx failed: %u",
              (unsigned long long)registerBase, status);
        return __UnitReservedFailed;
    }

    status = DMAIOMMUUnitGetPhysicalLimit(backend, &physicalLimit);
    if (status != OS_EOK) {
        ERROR("__CheckReservedLimits: reading the physical limit of the unit at %llx failed: %u",
              (unsigned long long)registerBase, status);
        return __UnitReservedFailed;
    }

    // The decoder made sure that the end is not below the base.
    if (memory->End > addressLimit || memory->End > physicalLimit) {
        WARNING("__CheckReservedLimits: VT-d unit at %llx, segment %u, can't map reserved memory 0x%llx to 0x%llx: "
                "its device address limit is 0x%llx and its physical limit 0x%llx",
                (unsigned long long)registerBase, memory->Segment,
                (unsigned long long)memory->Base, (unsigned long long)memory->End,
                (unsigned long long)addressLimit, (unsigned long long)physicalLimit);
        return __UnitReservedLimit;
    }
    return __UnitCreated;
}

// Checks that the range of a reserved memory entry holds no device address that
// the unit never translates, such as the addresses it takes as interrupt
// messages. A mapping has no effect there, so the device could not reach the
// memory behind it.
static enum __UnitResult
__CheckReservedAddresses(
    _In_ uint32_t                       unitIndex,
    _In_ const X86DmarReservedMemory_t* memory)
{
    uint64_t                       registerBase = g_catalogue.Units[unitIndex].RegisterBase;
    const DMAIOMMUReservedRange_t* ranges;
    uint32_t                       rangeCount;
    oserr_t                        status;

    status = DMAIOMMUUnitGetReservedRanges(VTDUnitGetBackend(g_units[unitIndex].Unit), &ranges, &rangeCount);
    if (status != OS_EOK) {
        ERROR("__CheckReservedAddresses: reading the untranslated addresses of the unit at %llx failed: %u",
              (unsigned long long)registerBase, status);
        return __UnitReservedFailed;
    }

    for (uint32_t i = 0; i < rangeCount; i++) {
        if (memory->Base <= ranges[i].Last && ranges[i].First <= memory->End) {
            WARNING("__CheckReservedAddresses: VT-d unit at %llx, segment %u, can't map reserved memory 0x%llx to "
                    "0x%llx: it never translates 0x%llx to 0x%llx",
                    (unsigned long long)registerBase, memory->Segment,
                    (unsigned long long)memory->Base, (unsigned long long)memory->End,
                    (unsigned long long)ranges[i].First, (unsigned long long)ranges[i].Last);
            return __UnitReservedAddress;
        }
    }
    return __UnitCreated;
}

// Checks that the range of a reserved memory entry holds no RAM that the kernel
// uses or hands out. A device that is given such RAM could change the memory of
// any process.
// One question covers a range that spans several entries of the memory map. The
// x86 classifier walks all of them and answers kernel RAM when any part of the
// range is kernel RAM, with the start of that part in EntryAddress. When the
// kernel could not keep the whole memory map, a range that no entry lists is
// answered as kernel RAM too, with 0 in EntryAddress. The range must have
// passed __CheckReservedLimits, so its length can't overflow.
static enum __UnitResult
__CheckReservedRam(
    _In_ uint32_t                       unitIndex,
    _In_ const X86DmarReservedMemory_t* memory)
{
    uint64_t                            registerBase = g_catalogue.Units[unitIndex].RegisterBase;
    FirmwareMemoryClassification_t classification;
    oserr_t                             status;

    status = ArchFirmwareClassifyMemory(memory->Base, (size_t)(memory->End - memory->Base + 1), &classification);
    if (status != OS_EOK) {
        ERROR("__CheckReservedRam: classifying reserved memory 0x%llx to 0x%llx of the unit at %llx failed: %u",
              (unsigned long long)memory->Base, (unsigned long long)memory->End,
              (unsigned long long)registerBase, status);
        return __UnitReservedFailed;
    }

    if (classification.Class == FirmwareMemoryClassKernelRam) {
        WARNING("__CheckReservedRam: VT-d unit at %llx, segment %u, can't map reserved memory 0x%llx to 0x%llx: "
                "it holds RAM that the kernel uses, at 0x%llx, memory map type %u",
                (unsigned long long)registerBase, memory->Segment,
                (unsigned long long)memory->Base, (unsigned long long)memory->End,
                (unsigned long long)classification.EntryAddress, classification.EntryType);
        return __UnitReservedRam;
    }
    return __UnitCreated;
}

// Checks every reserved memory entry that names a device behind a created unit.
// Returns __UnitCreated when all of them pass, or the first rule that failed.
// The limits come first, because the other two checks need a range inside the
// address space.
static enum __UnitResult
__CheckReservedMemory(
    _In_ uint32_t unitIndex)
{
    enum __UnitResult result;
    oserr_t           status;

    for (uint32_t i = 0; i < g_catalogue.ReservedMemoryCount; i++) {
        const X86DmarReservedMemory_t* memory = &g_catalogue.ReservedMemory[i];

        status = X86DmarMatchReservedMemory(&g_catalogue, i, unitIndex);
        if (status == OS_ENOENT) {
            continue;
        }
        if (status != OS_EOK) {
            ERROR("__CheckReservedMemory: matching reserved memory entry %u with the unit at %llx failed: %u",
                  i, (unsigned long long)g_catalogue.Units[unitIndex].RegisterBase, status);
            return __UnitReservedFailed;
        }

        result = __CheckReservedLimits(unitIndex, memory);
        if (result != __UnitCreated) {
            return result;
        }

        result = __CheckReservedAddresses(unitIndex, memory);
        if (result != __UnitCreated) {
            return result;
        }

        result = __CheckReservedRam(unitIndex, memory);
        if (result != __UnitCreated) {
            return result;
        }
    }
    return __UnitCreated;
}

// Reads what the start rules need, applies them in order and creates the unit
// when all of them hold. Returns __UnitCreated, or the first rule that failed.
// The reserved memory entries are checked last, because the limits of a unit
// are only known once it was created. A unit that fails there is freed again.
// The firmware state and the namespace devices are kept in the record in any
// case, because the DMA answers need them for a unit that is left alone.
static enum __UnitResult
__CheckUnit(
    _In_ uint32_t unitIndex)
{
    const X86DmarUnit_t* entry = &g_catalogue.Units[unitIndex];
    __UnitRecord_t*      record = &g_units[unitIndex];
    VTDDescription_t     description;
    enum __UnitResult    result;
    uint32_t             reservedMemory;
    oserr_t              status;

    description = (VTDDescription_t) {
        .RegisterBase = entry->RegisterBase,
        .RegisterLength = entry->RegisterLength,
        .Segment = entry->Segment,
        .HostAddressWidth = g_catalogue.HostAddressWidth
    };

    // The backend logs why the registers can't be read.
    record->ReadStatus = VTDReadFirmwareState(&description, &record->Firmware);
    if (record->ReadStatus != OS_EOK) {
        return __UnitUnreadable;
    }

    status = X86DmarCountNamespaceDevices(&g_catalogue, unitIndex, &record->NamespaceDevices);
    if (status != OS_EOK) {
        ERROR("__CheckUnit: counting the namespace devices of the unit at %llx failed: %u",
              (unsigned long long)entry->RegisterBase, status);
        return __UnitEntriesFailed;
    }

    status = X86DmarCountReservedMemory(&g_catalogue, unitIndex, &reservedMemory);
    if (status != OS_EOK) {
        ERROR("__CheckUnit: counting the reserved memory entries of the unit at %llx failed: %u",
              (unsigned long long)entry->RegisterBase, status);
        return __UnitEntriesFailed;
    }

    if (record->Firmware.State == VTDFirmwareTranslating) {
        return __UnitTranslating;
    }
    if (record->Firmware.State != VTDFirmwareIdle) {
        return __UnitInUse;
    }
    if (reservedMemory != 0 && !__MAP_RESERVED_MEMORY) {
        return __UnitReservedMemory;
    }
    if (record->NamespaceDevices != 0) {
        return __UnitNamespaceDevice;
    }

    // The backend logs why it refuses a unit.
    status = VTDUnitCreate(&description, &record->Unit);
    if (status != OS_EOK) {
        return __UnitCreateFailed;
    }

    // The checks log the entry that fails.
    result = __CheckReservedMemory(unitIndex);
    if (result != __UnitCreated) {
        __DestroyUnit(unitIndex);
    }
    return result;
}

// Finds the unit that keeps a segment back, or __NO_UNIT when every unit of
// the segment may be started. A translating unit is returned before any other,
// because it decides the DMA answer of the segment.
static uint32_t
__FindBlockingUnit(
    _In_ uint16_t segment)
{
    uint32_t blocking = __NO_UNIT;

    for (uint32_t i = 0; i < g_catalogue.UnitCount; i++) {
        if (g_catalogue.Units[i].Segment != segment) {
            continue;
        }

        if (g_units[i].Result == __UnitTranslating) {
            return i;
        }
        if (g_units[i].Result != __UnitCreated && blocking == __NO_UNIT) {
            blocking = i;
        }
    }
    return blocking;
}

// Leaves every unit of a segment as firmware set it up, because the unit at
// blockingIndex may not be started.
static void
__KeepSegmentBack(
    _In_ uint16_t segment,
    _In_ uint32_t blockingIndex)
{
    enum __UnitResult reason = g_units[blockingIndex].Result;

    for (uint32_t i = 0; i < g_catalogue.UnitCount; i++) {
        if (g_catalogue.Units[i].Segment != segment || g_units[i].Result != __UnitCreated) {
            continue;
        }
        __DestroyUnit(i);
        g_units[i].Result = __UnitSegmentKeptBack;
    }

    WARNING("__KeepSegmentBack: PCI segment %u gets %s, because of the unit at %llx: %s",
            segment, reason == __UnitTranslating ? "no DMA route" : "direct DMA",
            (unsigned long long)g_catalogue.Units[blockingIndex].RegisterBase, __ResultText(reason));
}

// Adds a function to the list, unless an earlier entry of the table named it.
static void
__AddFirmwareFunction(
    _InOut_ __FirmwareFunctions_t* functions,
    _In_    uint16_t               requesterID)
{
    for (uint32_t i = 0; i < functions->Count; i++) {
        if (functions->RequesterIDs[i] == requesterID) {
            return;
        }
    }

    if (functions->Count == VTD_MAX_PASS_THROUGH) {
        functions->LeftOut++;
        return;
    }
    functions->RequesterIDs[functions->Count] = requesterID;
    functions->Count++;
}

// Lists the functions behind a unit that one reserved memory entry names. Only
// an endpoint entry with one path step gives a requester ID: its start bus is
// the bus of the function. A longer path leads through bridges, and the bus
// behind a bridge is only known from PCI configuration space, which the kernel
// does not read. A bridge entry names everything below the bridge. The functions
// of such device entries stay blocked until they are connected, and one warning
// names the reserved memory entry.
static oserr_t
__ListFirmwareFunctions(
    _In_    uint32_t                       unitIndex,
    _In_    const X86DmarReservedMemory_t* memory,
    _InOut_ __FirmwareFunctions_t*         functions)
{
    uint64_t registerBase = g_catalogue.Units[unitIndex].RegisterBase;
    uint32_t unlisted = 0;
    uint32_t foundIndex;
    oserr_t  status;

    for (uint32_t i = 0; i < memory->DeviceCount; i++) {
        const X86DmarDevice_t* device = &g_catalogue.Devices[memory->FirstDevice + i];

        // The other types do not name PCI functions.
        if (device->Type != X86DmarDeviceEndpoint && device->Type != X86DmarDeviceBridge) {
            continue;
        }

        status = X86DmarFindUnit(
            &g_catalogue,
            memory->Segment,
            device->StartBus,
            device->Path,
            device->PathLength,
            &foundIndex
        );
        if (status == OS_ENOENT) {
            continue;
        }
        if (status != OS_EOK) {
            ERROR("__ListFirmwareFunctions: finding the unit of a device of reserved memory 0x%llx failed: %u",
                  (unsigned long long)memory->Base, status);
            return status;
        }

        // The devices of one entry can be behind different units.
        if (foundIndex != unitIndex) {
            continue;
        }

        if (device->Type != X86DmarDeviceEndpoint || device->PathLength != 1) {
            unlisted++;
            continue;
        }
        __AddFirmwareFunction(
            functions,
            (uint16_t)((device->StartBus << __REQUESTER_BUS_SHIFT) |
                       (device->Path[0].Device << __PATH_DEVICE_SHIFT) | device->Path[0].Function)
        );
    }

    if (unlisted != 0) {
        WARNING("__ListFirmwareFunctions: VT-d unit at %llx, segment %u, blocks devices of reserved memory 0x%llx to "
                "0x%llx until they are connected: %u of its device entries name a bridge or a device behind one",
                (unsigned long long)registerBase, memory->Segment,
                (unsigned long long)memory->Base, (unsigned long long)memory->End, unlisted);
    }
    return OS_EOK;
}

// Tells a unit which functions keep untranslated DMA until they are connected
// (VTDUnitSetPassThrough). These are the functions that reserved memory entries
// name, as firmware may still use them when the unit starts. Without a function
// the unit gets no list. That is always so without
// VALI_X86_IOMMU_RESERVED_MEMORY, as no unit with such an entry is added then.
// After a failure the unit is started all the same, and the functions are
// blocked until they are connected.
static void
__PassFirmwareFunctions(
    _In_ uint32_t unitIndex)
{
    uint64_t              registerBase = g_catalogue.Units[unitIndex].RegisterBase;
    __FirmwareFunctions_t functions = { 0 };
    oserr_t               status;

    // __ListFirmwareFunctions logs why it fails.
    for (uint32_t i = 0; i < g_catalogue.ReservedMemoryCount; i++) {
        status = __ListFirmwareFunctions(unitIndex, &g_catalogue.ReservedMemory[i], &functions);
        if (status != OS_EOK) {
            return;
        }
    }

    if (functions.LeftOut != 0) {
        WARNING("__PassFirmwareFunctions: VT-d unit at %llx, segment %u, passes at most %u functions through. "
                "It blocks those of %u more device entries until they are connected",
                (unsigned long long)registerBase, g_catalogue.Units[unitIndex].Segment,
                VTD_MAX_PASS_THROUGH, functions.LeftOut);
    }

    if (functions.Count == 0) {
        return;
    }

    // The backend names the functions when the unit can't pass a device through.
    status = VTDUnitSetPassThrough(g_units[unitIndex].Unit, &functions.RequesterIDs[0], functions.Count);
    if (status != OS_EOK && status != OS_ENOTSUPPORTED) {
        ERROR("__PassFirmwareFunctions: passing %u functions through the unit at %llx failed: %u",
              functions.Count, (unsigned long long)registerBase, status);
    }
}

// Adds every unit of a segment to the boot unit list. The static check above
// keeps the list from running out of room for x86 units. If a unit is refused
// anyway, the units before it are in the list for good and will be started, so
// X86IommuUnitsGetPciSegmentRoute gives such a segment no route.
// The functions that firmware still uses are handed over first, because a unit
// takes them only before its start, and the list can start every unit it holds.
static void
__AddSegment(
    _In_ uint16_t segment)
{
    oserr_t status;

    for (uint32_t i = 0; i < g_catalogue.UnitCount; i++) {
        if (g_catalogue.Units[i].Segment != segment) {
            continue;
        }

        __PassFirmwareFunctions(i);
        status = DMAIOMMUBootUnitsAdd(&g_vtdBootOps, g_units[i].Unit, &g_units[i].BootIndex);
        if (status != OS_EOK) {
            ERROR("__AddSegment: adding the unit at %llx of PCI segment %u to the boot unit list failed: %u",
                  (unsigned long long)g_catalogue.Units[i].RegisterBase, segment, status);
            __DestroyUnit(i);
            g_units[i].Result = __UnitAddFailed;
            continue;
        }
        g_units[i].Result = __UnitAdded;
    }
}

// Applies the segment rule: all units of a segment are added, or none.
static void
__DecideSegment(
    _In_ uint16_t segment)
{
    uint32_t blockingIndex = __FindBlockingUnit(segment);

    if (blockingIndex != __NO_UNIT) {
        __KeepSegmentBack(segment, blockingIndex);
        return;
    }
    __AddSegment(segment);
}

// Tells whether a unit before unitIndex has the same segment, so the segment
// has been decided already.
static bool
__IsSegmentDecided(
    _In_ uint32_t unitIndex)
{
    for (uint32_t i = 0; i < unitIndex; i++) {
        if (g_catalogue.Units[i].Segment == g_catalogue.Units[unitIndex].Segment) {
            return true;
        }
    }
    return false;
}

// Logs each reserved memory range that will be mapped for the devices behind an
// added unit. There is none without VALI_X86_IOMMU_RESERVED_MEMORY.
static void
__LogReservedMemory(
    _In_ uint32_t unitIndex)
{
    oserr_t status;

    for (uint32_t i = 0; i < g_catalogue.ReservedMemoryCount; i++) {
        const X86DmarReservedMemory_t* memory = &g_catalogue.ReservedMemory[i];

        status = X86DmarMatchReservedMemory(&g_catalogue, i, unitIndex);
        if (status == OS_ENOENT) {
            continue;
        }
        if (status != OS_EOK) {
            ERROR("__LogReservedMemory: matching reserved memory entry %u with the unit at %llx failed: %u",
                  i, (unsigned long long)g_catalogue.Units[unitIndex].RegisterBase, status);
            return;
        }

        DEBUG("__LogReservedMemory: VT-d unit at %llx, segment %u, will map reserved memory 0x%llx to 0x%llx "
              "one to one",
              (unsigned long long)g_catalogue.Units[unitIndex].RegisterBase, memory->Segment,
              (unsigned long long)memory->Base, (unsigned long long)memory->End);
    }
}

// Logs the decision about one unit. The boot unit list names a unit only by
// its index, so the line for an added unit ties that index to its registers.
static void
__LogUnit(
    _In_ uint32_t unitIndex)
{
    const X86DmarUnit_t*  entry = &g_catalogue.Units[unitIndex];
    const __UnitRecord_t* record = &g_units[unitIndex];

    if (record->Result == __UnitAdded) {
        DEBUG("__LogUnit: VT-d unit at %llx, segment %u, is waiting to be started as IOMMU unit %u",
              (unsigned long long)entry->RegisterBase, entry->Segment, record->BootIndex);
        __LogReservedMemory(unitIndex);
        return;
    }
    WARNING("__LogUnit: VT-d unit at %llx, segment %u, is left as firmware set it up: %s",
            (unsigned long long)entry->RegisterBase, entry->Segment, __ResultText(record->Result));
}

// Tells whether discovery logs its report. A machine whose table has no reserved
// memory entry and whose units were all added has nothing to look into.
static bool
__IsReportNeeded(void)
{
    if (g_catalogue.ReservedMemoryCount != 0) {
        return true;
    }

    for (uint32_t i = 0; i < g_catalogue.UnitCount; i++) {
        if (g_units[i].Result != __UnitAdded) {
            return true;
        }
    }
    return false;
}

// Returns why the registers of a unit gave no report, for the log.
static const char*
__ReadFailureText(
    _In_ oserr_t status)
{
    switch (status) {
        case OS_ENOTSUPPORTED: return "its status register reads as all ones";
        case OS_EOOM:          return "its registers can't be mapped";
        default:               return "its registers can't be read";
    }
}

// Returns the table depths a unit walks, out of the two that the kernel builds.
static const char*
__TableLevelsText(
    _In_ const VTDFirmwareReport_t* report)
{
    if (report->Walks3Levels && report->Walks4Levels) {
        return "3 and 4";
    }
    if (report->Walks3Levels) {
        return "only 3";
    }
    return report->Walks4Levels ? "only 4" : "neither 3 nor 4";
}

// Returns which running device accesses a unit can wait for.
static const char*
__DrainText(
    _In_ const VTDFirmwareReport_t* report)
{
    if (report->DrainsReads && report->DrainsWrites) {
        return "drains reads and writes";
    }
    if (report->DrainsReads) {
        return "drains only reads";
    }
    return report->DrainsWrites ? "drains only writes" : "drains nothing";
}

// Logs what the registers of one unit showed before the kernel touched them:
// the raw values with what firmware left on, and what the unit can do. The
// lines are read from a photo of the screen, so each one names the unit and is
// kept short enough for one row.
static void
__ReportUnit(
    _In_ uint32_t unitIndex)
{
    const X86DmarUnit_t*       entry = &g_catalogue.Units[unitIndex];
    const __UnitRecord_t*      record = &g_units[unitIndex];
    const VTDFirmwareReport_t* report = &record->Firmware;
    bool                       idle = report->State == VTDFirmwareIdle;

    if (record->ReadStatus != OS_EOK) {
        WARNING("__ReportUnit: VT-d unit at %llx, segment %u, can't be described: %s (%u)",
                (unsigned long long)entry->RegisterBase, entry->Segment,
                __ReadFailureText(record->ReadStatus), record->ReadStatus);
        return;
    }

    WARNING("__ReportUnit: VT-d unit at %llx, segment %u, status 0x%x, capability 0x%llx, extended 0x%llx, "
            "left on:%s%s%s%s%s",
            (unsigned long long)entry->RegisterBase, entry->Segment, report->GlobalStatus,
            (unsigned long long)report->Capability, (unsigned long long)report->ExtendedCapability,
            idle ? " nothing" : "",
            report->TranslationOn ? " translation" : "",
            report->QueueOn ? " queue" : "",
            report->RemappingOn ? " interrupt-remapping" : "",
            report->ProtectedMemoryOn ? " protected-memory" : "");

    if (!report->CapabilitiesValid) {
        WARNING("__ReportUnit: VT-d unit at %llx can't say what it supports: its capability registers read as "
                "all ones",
                (unsigned long long)entry->RegisterBase);
        return;
    }

    WARNING("__ReportUnit: VT-d unit at %llx has %s queue, walks %s table levels, %s write buffer flushes, "
            "%s pass through, %s",
            (unsigned long long)entry->RegisterBase,
            report->HasQueue ? "a" : "no",
            __TableLevelsText(report),
            report->NeedsBufferFlush ? "needs" : "needs no",
            report->PassesThrough ? "can" : "can't",
            __DrainText(report));
}

// Returns what a class of the memory classifier means for a device that keeps
// using the memory, for the log.
static const char*
__MemoryClassText(
    _In_ enum FirmwareMemoryClass memoryClass)
{
    switch (memoryClass) {
        case FirmwareMemoryClassDevice:      return "reserved or device memory";
        case FirmwareMemoryClassFirmwareRam: return "firmware RAM";
        case FirmwareMemoryClassKernelRam:   return "kernel RAM";
    }
    return "unknown memory";
}

// Logs the range of one reserved memory entry and what the memory classifier
// says about it. A range can hold several kinds of memory. Any part that is
// kernel RAM then decides the class, and without one any part that is firmware
// RAM. The line names the memory map entry of the part that decided by its type
// (enum VBootMemoryType) and by the address where the part starts, or says that
// no entry lists that part.
static void
__ReportReservedRange(
    _In_ uint32_t                       unitIndex,
    _In_ const X86DmarReservedMemory_t* memory)
{
    uint64_t                            registerBase = g_catalogue.Units[unitIndex].RegisterBase;
    FirmwareMemoryClassification_t classification;
    oserr_t                             status;

    // The classifier needs an address after the range. The decoder accepts a
    // range up to the last 64-bit address, and that one has none.
    if (memory->End == UINT64_MAX) {
        WARNING("__ReportReservedRange: VT-d unit at %llx, segment %u, reserved memory 0x%llx to 0x%llx ends with the "
                "address space",
                (unsigned long long)registerBase, memory->Segment,
                (unsigned long long)memory->Base, (unsigned long long)memory->End);
        return;
    }

    status = ArchFirmwareClassifyMemory(memory->Base, (size_t)(memory->End - memory->Base + 1), &classification);
    if (status != OS_EOK) {
        ERROR("__ReportReservedRange: classifying reserved memory 0x%llx to 0x%llx of the unit at %llx failed: %u",
              (unsigned long long)memory->Base, (unsigned long long)memory->End,
              (unsigned long long)registerBase, status);
        return;
    }

    if (classification.Listing == FirmwareMemoryVisibilityNone) {
        WARNING("__ReportReservedRange: VT-d unit at %llx, segment %u, reserved memory 0x%llx to 0x%llx is %s, "
                "not in the memory map",
                (unsigned long long)registerBase, memory->Segment,
                (unsigned long long)memory->Base, (unsigned long long)memory->End,
                __MemoryClassText(classification.Class));
        return;
    }
    WARNING("__ReportReservedRange: VT-d unit at %llx, segment %u, reserved memory 0x%llx to 0x%llx is %s, "
            "map type %u at 0x%llx",
            (unsigned long long)registerBase, memory->Segment,
            (unsigned long long)memory->Base, (unsigned long long)memory->End,
            __MemoryClassText(classification.Class), classification.EntryType,
            (unsigned long long)classification.EntryAddress);
}

// Reports every reserved memory entry that names a device behind one unit, in
// builds with and without VALI_X86_IOMMU_RESERVED_MEMORY.
static void
__ReportReservedMemory(
    _In_ uint32_t unitIndex)
{
    oserr_t status;

    for (uint32_t i = 0; i < g_catalogue.ReservedMemoryCount; i++) {
        status = X86DmarMatchReservedMemory(&g_catalogue, i, unitIndex);
        if (status == OS_ENOENT) {
            continue;
        }
        if (status != OS_EOK) {
            ERROR("__ReportReservedMemory: matching reserved memory entry %u with the unit at %llx failed: %u",
                  i, (unsigned long long)g_catalogue.Units[unitIndex].RegisterBase, status);
            return;
        }
        __ReportReservedRange(unitIndex, &g_catalogue.ReservedMemory[i]);
    }
}

// Finds a unit that firmware left translating and that has an entry for an
// ACPI namespace device, or __NO_UNIT when there is none.
static uint32_t
__FindTranslatedNamespaceUnit(void)
{
    for (uint32_t i = 0; i < g_catalogue.UnitCount; i++) {
        if (g_units[i].Firmware.State == VTDFirmwareTranslating && g_units[i].NamespaceDevices != 0) {
            return i;
        }
    }
    return __NO_UNIT;
}

// Discovery runs in this order:
// 1. The table is decoded. Without one there is nothing to do.
// 2. Every unit is checked against the start rules, and created when it passes.
//    This comes before any segment is decided, because one unit that fails
//    keeps the whole segment back.
// 3. Every segment is decided once, at its first unit. Only here units enter
//    the boot unit list, as a unit can't be taken out of it again.
// 4. The result of every unit is logged, when it can't change any more.
// 5. The report is logged if there is something to look into. It uses the
//    register values of step 2, so no register is read again.
oserr_t
X86IommuUnitsDiscover(void)
{
    uint32_t namespaceIndex;
    oserr_t  status;

    if (g_catalogue.State != X86DmarCatalogueEmpty) {
        ERROR("X86IommuUnitsDiscover: the DMAR table has already been decoded");
        return OS_EBUSY;
    }

    // OS_ENOENT means firmware has no DMAR table, so it describes no unit. For
    // any other failure X86DmarRead has logged the reason. The catalogue is
    // empty in both cases, so every segment keeps direct DMA.
    status = X86DmarRead(&g_catalogue);
    if (status == OS_ENOENT) {
        TRACE("X86IommuUnitsDiscover: firmware has no DMAR table");
        return status;
    }
    if (status != OS_EOK) {
        return status;
    }

    for (uint32_t i = 0; i < g_catalogue.UnitCount; i++) {
        g_units[i].Result = __CheckUnit(i);
    }

    for (uint32_t i = 0; i < g_catalogue.UnitCount; i++) {
        if (!__IsSegmentDecided(i)) {
            __DecideSegment(g_catalogue.Units[i].Segment);
        }
    }

    for (uint32_t i = 0; i < g_catalogue.UnitCount; i++) {
        __LogUnit(i);
    }

    if (__IsReportNeeded()) {
        for (uint32_t i = 0; i < g_catalogue.UnitCount; i++) {
            __ReportUnit(i);
            __ReportReservedMemory(i);
        }
    }

    namespaceIndex = __FindTranslatedNamespaceUnit();
    if (namespaceIndex != __NO_UNIT) {
        WARNING("X86IommuUnitsDiscover: no ACPI namespace device gets DMA, because firmware left the unit "
                "at %llx translating and it serves at least one of them",
                (unsigned long long)g_catalogue.Units[namespaceIndex].RegisterBase);
    }
    return OS_EOK;
}

oserr_t
X86IommuUnitsGetPciSegmentRoute(
    _In_  uint32_t              segment,
    _Out_ OSFirmwareDmaRoute_t* routeOut)
{
    OSFirmwareDmaRoute_t route = { 0 };
    uint64_t             lowestLimit = UINT64_MAX;
    uint64_t             unitLimit;
    uint32_t             units = 0;
    uint32_t             addedUnits = 0;
    bool                 translating = false;
    oserr_t              status;

    if (routeOut == NULL) {
        ERROR("X86IommuUnitsGetPciSegmentRoute: missing route output for segment %u", segment);
        return OS_EINVALPARAMS;
    }

    // Without a decoded table the catalogue has no unit, and neither has a
    // segment number above 16 bits.
    for (uint32_t i = 0; i < g_catalogue.UnitCount; i++) {
        if (g_catalogue.Units[i].Segment != segment) {
            continue;
        }

        units++;
        if (g_units[i].Firmware.State == VTDFirmwareTranslating) {
            translating = true;
        }
        if (g_units[i].Result != __UnitAdded) {
            continue;
        }

        status = DMAIOMMUUnitGetAddressLimit(VTDUnitGetBackend(g_units[i].Unit), &unitLimit);
        if (status != OS_EOK) {
            ERROR("X86IommuUnitsGetPciSegmentRoute: reading the address limit of the unit at %llx failed: %u",
                  (unsigned long long)g_catalogue.Units[i].RegisterBase, status);
            return status;
        }
        if (unitLimit < lowestLimit) {
            lowestLimit = unitLimit;
        }
        addedUnits++;
    }

    // Discovery has logged why a segment has no route. A segment with some of
    // its units in the boot unit list has none either: those units block the
    // DMA of devices they have no entry for, and the others translate nothing.
    if (translating || (addedUnits != 0 && addedUnits != units)) {
        TRACE("X86IommuUnitsGetPciSegmentRoute: segment %u has no DMA route", segment);
        route.Status = OS_ENOTSUPPORTED;
        *routeOut = route;
        return OS_EOK;
    }

    // lowestLimit is still UINT64_MAX when no unit was added, which is the
    // limit of direct DMA.
    route.Status = OS_EOK;
    route.Flags = addedUnits != 0 ? ACPI_PCI_DMA_TRANSLATED : ACPI_PCI_DMA_DIRECT;
    route.TableCoherent = 1;
    route.AddressLimit = lowestLimit;
    if (addedUnits != 0) {
        DEBUG("X86IommuUnitsGetPciSegmentRoute: segment %u is translated, VT-d units %u, limit=0x%llx",
              segment, addedUnits, (unsigned long long)lowestLimit);
    }
    *routeOut = route;
    return OS_EOK;
}

// Turns the path bytes of a requester into the steps that the decoder takes.
// path must hold DMA_PCI_PATH_MAX steps.
static oserr_t
__ReadRequesterPath(
    _In_  const OSDmaRequester_t* requester,
    _Out_ X86DmarPathStep_t*      path)
{
    if (requester->PathLength > DMA_PCI_PATH_MAX) {
        ERROR("__ReadRequesterPath: %u:%04x has %u path steps, the limit is %u",
              requester->Segment, requester->Id, requester->PathLength, DMA_PCI_PATH_MAX);
        return OS_EINVALPARAMS;
    }

    for (uint32_t i = 0; i < requester->PathLength; i++) {
        path[i].Device = requester->Path[i] >> __PATH_DEVICE_SHIFT;
        path[i].Function = requester->Path[i] & __PATH_FUNCTION_MASK;
    }
    return OS_EOK;
}

oserr_t
X86IommuUnitsResolvePci(
    _In_  const OSDmaRequester_t* requester,
    _Out_ DMAIOMMURoute_t*        routeOut)
{
    X86DmarPathStep_t path[DMA_PCI_PATH_MAX];
    DMAIOMMUUnit_t*   backend;
    uint64_t          unitLimit;
    uint32_t          unitIndex;
    oserr_t           status;

    if (requester == NULL || routeOut == NULL) {
        ERROR("X86IommuUnitsResolvePci: missing requester or route output");
        return OS_EINVALPARAMS;
    }

    // The table names a device by its path, so a function without a known path
    // can't be looked up.
    if (requester->PathLength == 0) {
        TRACE("X86IommuUnitsResolvePci: %u:%04x has no known path", requester->Segment, requester->Id);
        return OS_ENOTSUPPORTED;
    }

    // __ReadRequesterPath logs why it refuses a path.
    status = __ReadRequesterPath(requester, &path[0]);
    if (status != OS_EOK) {
        return status;
    }

    // Without a decoded table no unit was started. The table holds 16-bit
    // segment numbers, so no unit has a larger one.
    if (g_catalogue.State != X86DmarCatalogueDecoded || requester->Segment > UINT16_MAX) {
        return OS_ENOENT;
    }

    status = X86DmarFindUnit(
        &g_catalogue,
        (uint16_t)requester->Segment,
        requester->RootBus,
        &path[0],
        requester->PathLength,
        &unitIndex
    );
    if (status == OS_ENOENT) {
        TRACE("X86IommuUnitsResolvePci: no unit serves %u:%04x", requester->Segment, requester->Id);
        return status;
    }
    if (status != OS_EOK) {
        ERROR("X86IommuUnitsResolvePci: finding the unit of %u:%04x failed: %u",
              requester->Segment, requester->Id, status);
        return status;
    }

    // Discovery has logged why a unit was not added.
    if (g_units[unitIndex].Result != __UnitAdded) {
        TRACE("X86IommuUnitsResolvePci: %u:%04x is behind a unit that is not started at boot",
              requester->Segment, requester->Id);
        return OS_ENOTSUPPORTED;
    }

    // The list answers OS_ENOENT for a unit that still waits and for one that
    // failed to start. It logs a failed start.
    status = DMAIOMMUBootUnitsGetStartedUnit(g_units[unitIndex].BootIndex, &backend);
    if (status == OS_ENOENT) {
        TRACE("X86IommuUnitsResolvePci: %u:%04x is behind a unit that has not started",
              requester->Segment, requester->Id);
        return OS_ENOTSUPPORTED;
    }
    if (status != OS_EOK) {
        ERROR("X86IommuUnitsResolvePci: reading the boot unit of %u:%04x failed: %u",
              requester->Segment, requester->Id, status);
        return status;
    }

    status = DMAIOMMUUnitGetAddressLimit(backend, &unitLimit);
    if (status != OS_EOK) {
        ERROR("X86IommuUnitsResolvePci: reading the address limit of the unit of %u:%04x failed: %u",
              requester->Segment, requester->Id, status);
        return status;
    }

    // A PCI function sends its 16-bit requester ID with every access, and the
    // unit looks the function up by it.
    routeOut->Unit = backend;
    routeOut->HardwareID = (uint16_t)requester->Id;
    routeOut->AddressBase = 0;
    routeOut->AddressLimit = unitLimit;
    routeOut->CachePolicy = SHMDeviceCacheCoherent;
    return OS_EOK;
}

oserr_t
X86IommuUnitsGetReservedMemory(
    _In_  const OSDmaRequester_t*  requester,
    _Out_ DMAIOMMUReservedRange_t* ranges,
    _In_  uint32_t                 capacity,
    _Out_ uint32_t*                countOut)
{
    X86DmarPathStep_t path[DMA_PCI_PATH_MAX];
    oserr_t           status;

    if (requester == NULL || ranges == NULL || countOut == NULL) {
        ERROR("X86IommuUnitsGetReservedMemory: missing requester, ranges or count output");
        return OS_EINVALPARAMS;
    }

    // Without the build option no started unit has reserved memory. The table
    // names PCI functions only, by a path and a 16-bit segment number.
    // The caller has found a started unit for the requester, and
    // X86IommuUnitsResolvePci finds none for a function without a path. So a
    // missing path, a missing table or a larger segment can't reach this point
    // for a started unit. They are still answered with no range.
    if (!__MAP_RESERVED_MEMORY || requester->Kind != DMA_REQUESTER_PCI || requester->PathLength == 0 ||
        g_catalogue.State != X86DmarCatalogueDecoded || requester->Segment > UINT16_MAX) {
        *countOut = 0;
        return OS_EOK;
    }

    // __ReadRequesterPath logs why it refuses a path.
    status = __ReadRequesterPath(requester, &path[0]);
    if (status != OS_EOK) {
        return status;
    }

    status = X86DmarFindReservedMemory(
        &g_catalogue,
        (uint16_t)requester->Segment,
        requester->RootBus,
        &path[0],
        requester->PathLength,
        ranges,
        capacity,
        countOut
    );
    if (status != OS_EOK) {
        ERROR("X86IommuUnitsGetReservedMemory: finding at most %u reserved memory ranges of %u:%04x failed: %u",
              capacity, requester->Segment, requester->Id, status);
        return status;
    }
    return OS_EOK;
}

oserr_t
X86IommuUnitsCheckNamespaceDevices(void)
{
    return __FindTranslatedNamespaceUnit() == __NO_UNIT ? OS_EOK : OS_ENOTSUPPORTED;
}
