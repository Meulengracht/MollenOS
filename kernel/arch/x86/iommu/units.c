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
 * x86 IOMMU units in normal boots (units.h). Keeps the decoded DMAR table,
 * applies the start rules to every unit, and adds the units of the segments
 * that pass to the shared boot unit list (memory/dma/iommu/boot-units.c),
 * which starts and polls them. For each unit of the table it keeps the index
 * the list gave it, or the reason why it was not added.
 */

#define __MODULE "X86IOMMU"

#include <debug.h>
#include <dma/iommu/backend.h>
#include <dma/iommu/boot-units.h>
#include <os/types/acpi_pci.h>
#include <string.h>

#include "dmar.h"
#include "units.h"
#include "vtd/vtd.h"

// Stands for "no unit" where an index into the decoded table is expected.
#define __NO_UNIT UINT32_MAX

// A path byte of a requester holds the PCI device number in bits 7:3 and the
// function number in bits 2:0.
#define __PATH_DEVICE_SHIFT  3U
#define __PATH_FUNCTION_MASK 0x07U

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
    __UnitSegmentKeptBack,  // Another unit of its segment may not be started.
    __UnitAddFailed         // The boot unit list refused it.
};

/**
 * @brief What discovery keeps for one unit of the decoded table.
 *
 * FirmwareState is what firmware left running. It stays VTDFirmwareIdle for a
 * unit whose registers can't be read, so such a unit does not count as
 * translating. Its Result keeps it from being started. NamespaceDevices is the
 * number of its device entries that name an ACPI namespace device. Unit is the
 * created unit, or NULL. BootIndex is the index in the shared boot unit list
 * and is only valid while Result is __UnitAdded.
 */
typedef struct __UnitRecord {
    enum __UnitResult     Result;
    enum VTDFirmwareState FirmwareState;
    uint32_t              NamespaceDevices;
    VTDUnit_t*            Unit;
    uint32_t              BootIndex;
} __UnitRecord_t;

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

static const DMAIOMMUBootUnitOps_t g_vtdBootOps = {
    .Start      = __StartVTD,
    .Poll       = __PollVTD,
    .GetBackend = __GetVTDBackend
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
        case __UnitSegmentKeptBack: return "another unit of its segment can't be started";
        case __UnitAddFailed:       return "the boot unit list refused it";
    }
    return "unknown";
}

// Reads what the start rules need, applies them in order and creates the unit
// when all of them hold. Returns __UnitCreated, or the first rule that failed.
// The firmware state and the namespace devices are kept in the record in any
// case, because the DMA answers need them for a unit that is left alone.
static enum __UnitResult
__CheckUnit(
    _In_ uint32_t unitIndex)
{
    const X86DmarUnit_t* entry = &g_catalogue.Units[unitIndex];
    __UnitRecord_t*      record = &g_units[unitIndex];
    VTDDescription_t     description;
    uint32_t             reservedMemory;
    oserr_t              status;

    description = (VTDDescription_t) {
        .RegisterBase = entry->RegisterBase,
        .RegisterLength = entry->RegisterLength,
        .Segment = entry->Segment,
        .HostAddressWidth = g_catalogue.HostAddressWidth
    };

    // The backend logs why the registers can't be read.
    status = VTDReadFirmwareState(&description, &record->FirmwareState);
    if (status != OS_EOK) {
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

    if (record->FirmwareState == VTDFirmwareTranslating) {
        return __UnitTranslating;
    }
    if (record->FirmwareState != VTDFirmwareIdle) {
        return __UnitInUse;
    }
    if (reservedMemory != 0) {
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
    return __UnitCreated;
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

// Adds every unit of a segment to the boot unit list. The static check above
// keeps the list from running out of room for x86 units. If a unit is refused
// anyway, the units before it are in the list for good and will be started, so
// X86IommuUnitsGetPciSegmentRoute gives such a segment no route.
static void
__AddSegment(
    _In_ uint16_t segment)
{
    oserr_t status;

    for (uint32_t i = 0; i < g_catalogue.UnitCount; i++) {
        if (g_catalogue.Units[i].Segment != segment) {
            continue;
        }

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
        return;
    }
    WARNING("__LogUnit: VT-d unit at %llx, segment %u, is left as firmware set it up: %s",
            (unsigned long long)entry->RegisterBase, entry->Segment, __ResultText(record->Result));
}

// Finds a unit that firmware left translating and that has an entry for an
// ACPI namespace device, or __NO_UNIT when there is none.
static uint32_t
__FindTranslatedNamespaceUnit(void)
{
    for (uint32_t i = 0; i < g_catalogue.UnitCount; i++) {
        if (g_units[i].FirmwareState == VTDFirmwareTranslating && g_units[i].NamespaceDevices != 0) {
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
        if (g_units[i].FirmwareState == VTDFirmwareTranslating) {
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
    if (requester->PathLength > DMA_PCI_PATH_MAX) {
        ERROR("X86IommuUnitsResolvePci: %u:%04x has %u path steps, the limit is %u",
              requester->Segment, requester->Id, requester->PathLength, DMA_PCI_PATH_MAX);
        return OS_EINVALPARAMS;
    }

    // Without a decoded table no unit was started. The table holds 16-bit
    // segment numbers, so no unit has a larger one.
    if (g_catalogue.State != X86DmarCatalogueDecoded || requester->Segment > UINT16_MAX) {
        return OS_ENOENT;
    }

    for (uint32_t i = 0; i < requester->PathLength; i++) {
        path[i].Device = requester->Path[i] >> __PATH_DEVICE_SHIFT;
        path[i].Function = requester->Path[i] & __PATH_FUNCTION_MASK;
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
    routeOut->AddressLimit = unitLimit;
    routeOut->CachePolicy = SHMDeviceCacheCoherent;
    return OS_EOK;
}

oserr_t
X86IommuUnitsCheckNamespaceDevices(void)
{
    return __FindTranslatedNamespaceUnit() == __NO_UNIT ? OS_EOK : OS_ENOTSUPPORTED;
}
