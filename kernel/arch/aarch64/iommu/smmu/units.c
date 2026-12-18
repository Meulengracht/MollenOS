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
 * Arm SMMU units in normal boots. Keeps the decoded IORT, applies the start
 * rules, probes the units that pass them and adds those to the shared boot
 * unit list (memory/dma/iommu/boot-units.c), which starts and polls them.
 * For each unit of the discovery table it keeps the index the list gave it.
 *
 * It also answers whether a named component may use direct DMA through an
 * MMU-500 that is not started (D20 of docs/acpi-device-bus-design.md). The
 * state of such a unit is read once, at the first question that needs it,
 * and kept for the boot (mmu500/fwstate.c).
 */

#include <debug.h>
#include <dma/iommu/boot-units.h>
#include <heap.h>
#include <mutex.h>
#include <string.h>

#include <arm64/iort.h>
#include <arm64/memory.h>
#include <arm64/smmu-discovery.h>
#include <arm64/smmu-table.h>
#include <arm64/smmu500-fwstate.h>
#include <arm64/smmuv3.h>
#include "units.h"

// Boot unit list index of a discovery table unit that was not added to the
// list: a start rule failed, probing failed or adding failed. The unit stays
// as firmware set it up. The shared list answers OS_ENOENT for this index.
#define __ARM_SMMU_NO_BOOT_INDEX UINT32_MAX

// The decoded IORT, kept for the whole boot. It is written once on the boot
// core before secondary cores and threads can read it. g_bootIndexes holds
// the boot unit list index of each unit of the discovery table, or
// __ARM_SMMU_NO_BOOT_INDEX. It is written by discovery on the boot core and
// does not change after that.
static ArmSMMUDiscovery_t* g_discovery;
static uint32_t            g_bootIndexes[ARM_SMMU_MAX_UNITS];

// The firmware state of each MMU-500 of the discovery table that a question
// about a named component needed, or NULL while it was not needed. A unit is
// read at most once per boot, whatever the result, and the state never
// changes afterwards. g_firmwareStateLock serializes the questions, so two
// of them never read a unit at the same time.
static SMMU500FirmwareState_t* g_firmwareStates[ARM_SMMU_MAX_UNITS];
static Mutex_t                 g_firmwareStateLock = OS_MUTEX_INIT(MUTEX_FLAG_PLAIN);

// Every unit of the discovery table must fit in the shared boot unit list,
// so adding a unit that passed the start rules never fails for lack of room.
_Static_assert(ARM_SMMU_MAX_UNITS <= DMA_IOMMU_MAX_UNITS,
               "the boot unit list must be able to hold every SMMU unit");

// The SMMUv3 calls that the shared boot unit list makes for each unit.
static oserr_t
__StartSMMUv3(
    _In_ void* unit)
{
    return SMMUv3UnitStart(unit);
}

static oserr_t
__PollSMMUv3(
    _In_  void*                 unit,
    _Out_ struct DMAIOMMUFault* faults,
    _In_  uint32_t              capacity,
    _Out_ uint32_t*             countOut)
{
    return SMMUv3UnitPoll(unit, faults, capacity, countOut);
}

static struct DMAIOMMUUnit*
__GetSMMUv3Backend(
    _In_ void* unit)
{
    return SMMUv3UnitGetBackend(unit);
}

static const DMAIOMMUBootUnitOps_t g_smmuv3BootOps = {
    .Start      = __StartSMMUv3,
    .Poll       = __PollSMMUv3,
    .GetBackend = __GetSMMUv3Backend
};

// Checks the start rules that only need the decoded IORT. Returns NULL when
// the unit may be probed, otherwise a short reason for the log.
static const char*
__SkipReason(
    _In_ const ArmSMMUDiscovery_t* discovery,
    _In_ uint32_t                  unitIndex)
{
    const ArmSMMUDescription_t* unit = &discovery->Units[unitIndex];
    uint32_t                    pciMappings = 0;

    if (unit->Kind != ArmSMMUv3) {
        return "only SMMUv3 units are started in normal boots";
    }

    // A named component behind the unit is not managed in normal boots, so
    // starting the unit would cut off its DMA. PCI roots have no device path.
    for (uint32_t i = 0; i < discovery->SourceCount; i++) {
        const ArmSMMUSource_t* source = &discovery->Sources[i];

        for (uint32_t j = 0; j < source->RangeCount; j++) {
            const ArmSMMURouteRange_t* range = &discovery->Ranges[source->FirstRange + j];

            if (range->UnitIndex != unitIndex) {
                continue;
            }

            if (source->AcpiPath != NULL || source->DeviceTreeDevice != NULL) {
                return "it also serves a device that is not a PCI root";
            }
            pciMappings++;
        }
    }

    if (pciMappings == 0) {
        return "no PCI root uses it";
    }

    // Firmware DMA through a held stream ID must keep working, and starting
    // the unit would refuse it.
    for (uint32_t i = 0; i < discovery->HeldIdCount; i++) {
        if (discovery->HeldIds[i].UnitIndex == unitIndex) {
            return "firmware holds some of its stream IDs (IORT RMR)";
        }
    }
    return NULL;
}

// Applies the start rules to one unit, probes it if they pass and adds it to
// the boot unit list. A unit that is skipped is logged and keeps
// __ARM_SMMU_NO_BOOT_INDEX. The list names a unit only by its index, so the
// line for an added unit ties that index to the register address.
static void
__ProbeUnit(
    _In_ uint32_t unitIndex)
{
    const ArmSMMUDescription_t* description = &g_discovery->Units[unitIndex];
    SMMUv3Unit_t*               unit = NULL;
    const char*                 reason;
    uint32_t                    bootIndex;
    oserr_t                     createStatus;
    oserr_t                     addStatus;

    reason = __SkipReason(g_discovery, unitIndex);
    if (reason != NULL) {
        WARNING("__ProbeUnit: SMMU at %llx is left as firmware set it up: %s",
                (unsigned long long)description->RegisterBase, reason);
        return;
    }

    createStatus = SMMUv3UnitCreate(description, &unit);
    if (createStatus != OS_EOK) {
        WARNING("__ProbeUnit: SMMU at %llx is left as firmware set it up: probing failed (%u)",
                (unsigned long long)description->RegisterBase, createStatus);
        return;
    }

    // The static check above keeps the list from running out of room. The
    // probed unit has only read registers, so leaving it alone is safe.
    addStatus = DMAIOMMUBootUnitsAdd(&g_smmuv3BootOps, unit, &bootIndex);
    if (addStatus != OS_EOK) {
        ERROR("__ProbeUnit: SMMU at %llx is left as firmware set it up: adding it to the boot unit list failed (%u)",
              (unsigned long long)description->RegisterBase, addStatus);
        return;
    }

    g_bootIndexes[unitIndex] = bootIndex;
    DEBUG("__ProbeUnit: SMMU at %llx is waiting to be started as IOMMU unit %u",
          (unsigned long long)description->RegisterBase, bootIndex);
}

oserr_t
ArmSMMUUnitsDiscover(void)
{
    const ArmIortCatalogue_t* catalogue;
    oserr_t                   status;

    if (g_discovery != NULL) {
        ERROR("ArmSMMUUnitsDiscover: SMMU discovery has already run");
        return OS_EBUSY;
    }

    // OS_ENOENT means firmware has no IORT, so it describes no SMMU.
    status = ArmIortGetCatalogue(&catalogue);
    if (status == OS_ENOENT) {
        TRACE("ArmSMMUUnitsDiscover: firmware has no IORT");
        return status;
    }
    if (status != OS_EOK) {
        ERROR("ArmSMMUUnitsDiscover: reading the IORT catalogue failed: %u", status);
        return status;
    }

    status = ArmSMMUDiscoverIort(catalogue, &g_discovery);
    if (status != OS_EOK) {
        ERROR("ArmSMMUUnitsDiscover: decoding the SMMU units in the IORT failed: %u", status);
        return status;
    }

    // A unit counts as not added until __ProbeUnit has added it.
    for (uint32_t i = 0; i < ARM_SMMU_MAX_UNITS; i++) {
        g_bootIndexes[i] = __ARM_SMMU_NO_BOOT_INDEX;
    }

    for (uint32_t i = 0; i < g_discovery->UnitCount; i++) {
        __ProbeUnit(i);
    }
    return OS_EOK;
}

oserr_t
ArmSMMUUnitsGetTranslatedPciLimit(
    _In_  uint32_t  segment,
    _Out_ uint64_t* addressLimitOut)
{
    const ArmSMMUSource_t* root = NULL;

    if (addressLimitOut == NULL) {
        ERROR("ArmSMMUUnitsGetTranslatedPciLimit: missing limit output for segment %u", segment);
        return OS_EINVALPARAMS;
    }

    if (g_discovery == NULL) {
        return OS_ENOENT;
    }

    // PCI roots have no device path and are matched by segment. As for direct
    // DMA, a segment split over two root nodes is refused, because each node
    // could carry other rules.
    for (uint32_t i = 0; i < g_discovery->SourceCount; i++) {
        const ArmSMMUSource_t* source = &g_discovery->Sources[i];

        if (source->AcpiPath != NULL || source->DeviceTreeDevice != NULL || source->Segment != segment) {
            continue;
        }

        if (root != NULL) {
            WARNING("ArmSMMUUnitsGetTranslatedPciLimit: segment %u has more than one PCI root node in the IORT",
                    segment);
            return OS_ENOTSUPPORTED;
        }
        root = source;
    }

    if (root == NULL) {
        return OS_ENOENT;
    }

    if (root->Status != OS_EOK) {
        WARNING("ArmSMMUUnitsGetTranslatedPciLimit: segment %u has an unusable IORT route: %u",
                segment, root->Status);
        return OS_ENOTSUPPORTED;
    }

    if (root->CachePolicy != SHMDeviceCacheCoherent) {
        WARNING("ArmSMMUUnitsGetTranslatedPciLimit: segment %u does not keep device DMA coherent",
                segment);
        return OS_ENOTSUPPORTED;
    }

    // The root is translated when one usable mapping leads to a unit that is
    // started at boot. Mappings to other units only refuse the requester IDs
    // they cover, which ArmSMMUUnitsResolvePci decides for each function.
    // A unit that was not added has no boot index, and the list answers
    // OS_ENOENT for it.
    for (uint32_t i = 0; i < root->RangeCount; i++) {
        const ArmSMMURouteRange_t* range = &g_discovery->Ranges[root->FirstRange + i];
        enum DMAIOMMUBootUnitState state;
        oserr_t                    status;

        if (range->Status != OS_EOK || range->UnitIndex >= g_discovery->UnitCount) {
            continue;
        }

        status = DMAIOMMUBootUnitsGetState(g_bootIndexes[range->UnitIndex], &state);
        if (status != OS_EOK) {
            continue;
        }

        if (state == DMAIOMMUBootUnitWaiting || state == DMAIOMMUBootUnitStarted) {
            *addressLimitOut = root->AddressLimit;
            return OS_EOK;
        }
    }

    // The unit log already names each unit that is not started.
    TRACE("ArmSMMUUnitsGetTranslatedPciLimit: no mapping of segment %u leads to an SMMU that is started at boot",
          segment);
    return OS_ENOTSUPPORTED;
}

oserr_t
ArmSMMUUnitsResolvePci(
    _In_  uint32_t         segment,
    _In_  uint16_t         requesterId,
    _Out_ DMAIOMMURoute_t* routeOut)
{
    ArmSMMUDeviceRoute_t route;
    DMAIOMMUUnit_t*      backend;
    uint64_t             unitLimit;
    oserr_t              status;

    if (routeOut == NULL) {
        ERROR("ArmSMMUUnitsResolvePci: missing route output for %u:%04x", segment, requesterId);
        return OS_EINVALPARAMS;
    }

    // Without a decoded IORT no unit was started, so no SMMU translates for
    // any device.
    if (g_discovery == NULL) {
        return OS_ENOENT;
    }

    // OS_ENOENT means that no SMMU translates for the requester, for example
    // when its root only maps it to an ITS group. Other errors mean that the
    // firmware route cannot be used, which includes stream IDs held by
    // firmware. The lookup logs its own reasons.
    status = ArmSMMUResolvePci(g_discovery, segment, requesterId, &route);
    if (status != OS_EOK) {
        return status;
    }

    // A domain gets one hardware ID per requester (B3 of iommu-patch-4b.md).
    if (route.RequesterCount != 1) {
        WARNING("ArmSMMUUnitsResolvePci: %u:%04x has %u stream IDs, only one is supported",
                segment, requesterId, route.RequesterCount);
        return OS_ENOTSUPPORTED;
    }

    // Normal boots only translate for roots that keep device DMA coherent
    // with the CPU caches, as for direct DMA (B5 of iommu-patch-4b.md).
    if (route.CachePolicy != SHMDeviceCacheCoherent) {
        WARNING("ArmSMMUUnitsResolvePci: %u:%04x is behind a root without coherent DMA",
                segment, requesterId);
        return OS_ENOTSUPPORTED;
    }

    if (route.UnitIndex >= g_discovery->UnitCount) {
        ERROR("ArmSMMUUnitsResolvePci: %u:%04x maps to unit %u, but only %u units exist",
              segment, requesterId, route.UnitIndex, g_discovery->UnitCount);
        return OS_ENOTSUPPORTED;
    }

    // The unit log already names a unit that was skipped or failed to start.
    // The list answers OS_ENOENT for both, and for a unit still waiting.
    status = DMAIOMMUBootUnitsGetStartedUnit(g_bootIndexes[route.UnitIndex], &backend);
    if (status == OS_ENOENT) {
        TRACE("ArmSMMUUnitsResolvePci: %u:%04x is behind an SMMU that was not started",
              segment, requesterId);
        return OS_ENOTSUPPORTED;
    }
    if (status != OS_EOK) {
        ERROR("ArmSMMUUnitsResolvePci: reading the boot unit of the SMMU for %u:%04x failed: %u",
              segment, requesterId, status);
        return status;
    }

    status = DMAIOMMUUnitGetAddressLimit(backend, &unitLimit);
    if (status != OS_EOK) {
        ERROR("ArmSMMUUnitsResolvePci: reading the address limit of the SMMU for %u:%04x failed: %u",
              segment, requesterId, status);
        return status;
    }

    routeOut->Unit = backend;
    routeOut->HardwareID = route.Requesters[0];
    routeOut->AddressLimit = route.AddressLimit < unitLimit ? route.AddressLimit : unitLimit;
    routeOut->CachePolicy = route.CachePolicy;
    return OS_EOK;
}

// Returns the firmware state of an MMU-500 of the discovery table, reading
// the unit on the first call. A line before the first register read names
// the unit and the device that asked, at warning level so the screen shows
// it: a unit that hangs the machine on the read leaves that line last. A
// second line says how the read ended. Returns NULL only when there was no
// memory for the state, and then no register was read. Call with
// g_firmwareStateLock held.
static const SMMU500FirmwareState_t*
__FirmwareState(
    _In_ uint32_t    unitIndex,
    _In_ const char* path)
{
    const ArmSMMUDescription_t* description = &g_discovery->Units[unitIndex];
    SMMU500FirmwareState_t*     state;
    uintptr_t                   registers;

    if (g_firmwareStates[unitIndex] != NULL) {
        return g_firmwareStates[unitIndex];
    }

    state = kmalloc(sizeof(SMMU500FirmwareState_t));
    if (state == NULL) {
        ERROR("smmu: no memory to read the MMU-500 at 0x%llx for %s",
              (unsigned long long)description->RegisterBase, path);
        return NULL;
    }

    WARNING("smmu: reading MMU-500 at 0x%llx (read-only) for %s",
            (unsigned long long)description->RegisterBase, path);
    registers = Arm64MapDevice(description->RegisterBase, description->RegisterLength);
    if (registers == 0) {
        memset(state, 0, sizeof(SMMU500FirmwareState_t));
        state->Kind = SMMU500FirmwareUnitUnreadable;
        state->Failure = "its register window could not be mapped";
    } else {
        SMMU500FirmwareStateRead(registers, description->RegisterLength, state);
    }

    if (state->Kind == SMMU500FirmwareUnitRead) {
        WARNING("smmu: read MMU-500 at 0x%llx: sCR0 0x%x, sIDR0 0x%x, sIDR1 0x%x, revision 0x%x, "
                "%u of %u slots read, %u banks",
                (unsigned long long)description->RegisterBase, state->Control, state->Id0, state->Id1,
                state->Id7 & 0xFFU, state->SlotsRead, state->SlotCount, state->BankCount);
    } else {
        WARNING("smmu: read MMU-500 at 0x%llx: it can't be used: %s",
                (unsigned long long)description->RegisterBase, state->Failure);
    }
    g_firmwareStates[unitIndex] = state;
    return state;
}

// Checks every stream ID that one unit receives from the device. Returns
// OS_EOK when every one passes untranslated, with one line for the unit.
// Otherwise OS_ENOTSUPPORTED with one line that names the first stream that
// fails and why. Call with g_firmwareStateLock held.
static oserr_t
__CheckUnitStreams(
    _In_ uint32_t                    unitIndex,
    _In_ const char*                 path,
    _In_ const ArmSMMUDeviceRoute_t* route)
{
    const ArmSMMUDescription_t*   description = &g_discovery->Units[unitIndex];
    const SMMU500FirmwareState_t* state;
    enum SMMU500StreamVerdict     verdict = SMMU500StreamUnitUnreadable;
    enum SMMU500StreamVerdict     firstVerdict = SMMU500StreamUnitUnreadable;
    uint32_t                      firstSlot = UINT32_MAX;
    uint32_t                      firstBank = UINT32_MAX;
    uint32_t                      slot;
    uint32_t                      bank;

    // Translated DMA for named components is not built, so a unit that is
    // started, or an SMMUv3 that never is, gives no route.
    if (description->Kind != ArmSMMU500 || g_bootIndexes[unitIndex] != __ARM_SMMU_NO_BOOT_INDEX) {
        WARNING("smmu: %s: no DMA route, its streams go to an SMMU at 0x%llx that is not a stopped MMU-500",
                path, (unsigned long long)description->RegisterBase);
        return OS_ENOTSUPPORTED;
    }

    state = __FirmwareState(unitIndex, path);
    if (state == NULL) {
        return OS_EOOM;
    }
    if (state->Kind != SMMU500FirmwareUnitRead) {
        WARNING("smmu: %s: no DMA route, the MMU-500 at 0x%llx can't be judged: %s",
                path, (unsigned long long)description->RegisterBase, state->Failure);
        return OS_ENOTSUPPORTED;
    }

    for (uint32_t i = 0; i < route->RequesterCount; i++) {
        verdict = SMMU500FirmwareStreamCheck(state, route->Requesters[i], &slot, &bank);
        if (!SMMU500StreamVerdictIsDirect(verdict)) {
            WARNING("smmu: %s: no DMA route, stream 0x%x on the MMU-500 at 0x%llx %s (slot %d, bank %d)",
                    path, route->Requesters[i], (unsigned long long)description->RegisterBase,
                    SMMU500StreamVerdictText(verdict), (int)slot, (int)bank);
            return OS_ENOTSUPPORTED;
        }
        if (i == 0) {
            firstVerdict = verdict;
            firstSlot = slot;
            firstBank = bank;
        }
    }

    // The line names the first stream, which is enough for a photo.
    WARNING("smmu: %s: the MMU-500 at 0x%llx passes its streams untranslated (count %u), stream 0x%x %s "
            "(slot %d, bank %d)",
            path, (unsigned long long)description->RegisterBase, route->RequesterCount, route->Requesters[0],
            SMMU500StreamVerdictText(firstVerdict), (int)firstSlot, (int)firstBank);
    return OS_EOK;
}

oserr_t
ArmSMMUUnitsCheckNamedComponent(
    _In_ const char* path)
{
    ArmSMMUDeviceRoute_t route;
    uint32_t             units = 0;
    oserr_t              status = OS_EOK;

    if (path == NULL) {
        ERROR("ArmSMMUUnitsCheckNamedComponent: missing path");
        return OS_EINVALPARAMS;
    }

    if (g_discovery == NULL) {
        WARNING("smmu: %s: no DMA route, the SMMU units of the IORT were not decoded", path);
        return OS_ENOTSUPPORTED;
    }

    // The units are checked in the order of the discovery table, and the
    // first stream that fails ends the check. A unit behind that one is then
    // not read.
    MutexLock(&g_firmwareStateLock);
    for (uint32_t unit = 0; unit < g_discovery->UnitCount; unit++) {
        status = ArmSMMUResolveAcpiDeviceOnUnit(g_discovery, path, unit, &route);
        if (status == OS_ENOENT) {
            status = OS_EOK;
            continue;
        }
        if (status != OS_EOK) {
            WARNING("smmu: %s: no DMA route, its IORT mappings can't be used (%u)", path, status);
            status = OS_ENOTSUPPORTED;
            break;
        }

        units++;
        status = __CheckUnitStreams(unit, path, &route);
        if (status != OS_EOK) {
            break;
        }
    }

    if (status == OS_EOK && units == 0) {
        WARNING("smmu: %s: no DMA route, no IORT mapping of it leads to an SMMU unit", path);
        status = OS_ENOTSUPPORTED;
    }
    MutexUnlock(&g_firmwareStateLock);
    return status;
}
