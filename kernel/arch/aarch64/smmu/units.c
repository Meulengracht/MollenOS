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
 * Arm SMMU units in normal boots. Keeps the decoded IORT and one record per
 * SMMU unit in it, indexed like the discovery table.
 */

#include <debug.h>

#include "../acpi/iort.h"
#include "discovery-private.h"
#include "units.h"
#include "v3/smmuv3.h"

// Boot-time state of one SMMU unit from the discovery table.
// SKIPPED:      a start rule failed or probing failed. The unit stays as
//               firmware set it up. This is the value until discovery has
//               probed the unit.
// PENDING:      probed by SMMUv3UnitCreate and waiting to be started.
// STARTED:      SMMUv3UnitStart succeeded. The unit translates DMA.
// START_FAILED: SMMUv3UnitStart failed. The unit keeps its partial hardware
//               state until shutdown, and no device behind it gets DMA.
enum __ArmSMMUBootUnitState {
    __ARM_SMMU_BOOT_UNIT_SKIPPED = 0,
    __ARM_SMMU_BOOT_UNIT_PENDING,
    __ARM_SMMU_BOOT_UNIT_STARTED,
    __ARM_SMMU_BOOT_UNIT_START_FAILED
};

// One unit from the discovery table. State holds an enum
// __ArmSMMUBootUnitState. It is atomic, because a route lookup may read it
// while the start thread changes it. Unit is set by discovery, before State
// becomes PENDING, and does not change after that.
typedef struct __ArmSMMUBootUnit {
    _Atomic(int)  State;
    SMMUv3Unit_t* Unit;
} __ArmSMMUBootUnit_t;

// The decoded IORT, kept for the whole boot. It is written once on the boot
// core before secondary cores and threads can read it. The unit records are
// written by discovery on the boot core and then by ArmSMMUUnitsStart on the
// start thread.
static ArmSMMUDiscovery_t* g_discovery;
static __ArmSMMUBootUnit_t g_units[ARM_SMMU_MAX_UNITS];

// The fault worker polls the indexes 0 to DMA_IOMMU_MAX_UNITS - 1, so every
// unit of the discovery table must have an index below that limit.
_Static_assert(ARM_SMMU_MAX_UNITS <= DMA_IOMMU_MAX_UNITS,
               "the fault worker must be able to poll every SMMU unit");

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

// Applies the start rules to one unit and probes it if they pass. A unit
// that is skipped is logged and keeps its SKIPPED record.
static void
__ProbeUnit(
    _In_ uint32_t unitIndex)
{
    const ArmSMMUDescription_t* description = &g_discovery->Units[unitIndex];
    __ArmSMMUBootUnit_t*        record = &g_units[unitIndex];
    const char*                 reason;
    oserr_t                     createStatus;

    reason = __SkipReason(g_discovery, unitIndex);
    if (reason != NULL) {
        WARNING("__ProbeUnit: SMMU at %llx is left as firmware set it up: %s",
                (unsigned long long)description->RegisterBase, reason);
        return;
    }

    createStatus = SMMUv3UnitCreate(description, &record->Unit);
    if (createStatus != OS_EOK) {
        WARNING("__ProbeUnit: SMMU at %llx is left as firmware set it up: probing failed (%u)",
                (unsigned long long)description->RegisterBase, createStatus);
        return;
    }

    atomic_store(&record->State, __ARM_SMMU_BOOT_UNIT_PENDING);
    DEBUG("__ProbeUnit: SMMU at %llx is waiting to be started",
          (unsigned long long)description->RegisterBase);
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

    for (uint32_t i = 0; i < g_discovery->UnitCount; i++) {
        __ProbeUnit(i);
    }
    return OS_EOK;
}

bool
ArmSMMUUnitsPending(void)
{
    if (g_discovery == NULL) {
        return false;
    }

    for (uint32_t i = 0; i < g_discovery->UnitCount; i++) {
        if (atomic_load(&g_units[i].State) == __ARM_SMMU_BOOT_UNIT_PENDING) {
            return true;
        }
    }
    return false;
}

void
ArmSMMUUnitsStart(void)
{
    if (g_discovery == NULL) {
        return;
    }

    for (uint32_t i = 0; i < g_discovery->UnitCount; i++) {
        __ArmSMMUBootUnit_t* record = &g_units[i];
        uint64_t             registerBase = g_discovery->Units[i].RegisterBase;
        oserr_t              startStatus;

        if (atomic_load(&record->State) != __ARM_SMMU_BOOT_UNIT_PENDING) {
            continue;
        }

        startStatus = SMMUv3UnitStart(record->Unit);
        if (startStatus != OS_EOK) {
            atomic_store(&record->State, __ARM_SMMU_BOOT_UNIT_START_FAILED);
            ERROR("ArmSMMUUnitsStart: starting the SMMU at %llx failed, devices behind it get no DMA: %u",
                  (unsigned long long)registerBase, startStatus);
            continue;
        }

        atomic_store(&record->State, __ARM_SMMU_BOOT_UNIT_STARTED);
        DEBUG("ArmSMMUUnitsStart: SMMU at %llx started", (unsigned long long)registerBase);
    }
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
    for (uint32_t i = 0; i < root->RangeCount; i++) {
        const ArmSMMURouteRange_t* range = &g_discovery->Ranges[root->FirstRange + i];
        int                        state;

        if (range->Status != OS_EOK || range->UnitIndex >= g_discovery->UnitCount) {
            continue;
        }

        state = atomic_load(&g_units[range->UnitIndex].State);
        if (state == __ARM_SMMU_BOOT_UNIT_PENDING || state == __ARM_SMMU_BOOT_UNIT_STARTED) {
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
    ArmSMMUDeviceRoute_t       route;
    const __ArmSMMUBootUnit_t* record;
    DMAIOMMUUnit_t*            backend;
    uint64_t                   unitLimit;
    oserr_t                    status;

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
    record = &g_units[route.UnitIndex];
    if (atomic_load(&record->State) != __ARM_SMMU_BOOT_UNIT_STARTED) {
        TRACE("ArmSMMUUnitsResolvePci: %u:%04x is behind an SMMU that was not started",
              segment, requesterId);
        return OS_ENOTSUPPORTED;
    }

    backend = SMMUv3UnitGetBackend(record->Unit);
    status = DMAIOMMUUnitGetAddressLimit(backend, &unitLimit);
    if (status != OS_EOK) {
        ERROR("ArmSMMUUnitsResolvePci: reading the address limit of the SMMU for %u:%04x failed: %u",
              segment, requesterId, status);
        return status;
    }

    routeOut->Unit = backend;
    routeOut->HardwareID = route.Requesters[0];
    routeOut->AddressLimit = route.AddressLimit < unitLimit ? route.AddressLimit : unitLimit;
    return OS_EOK;
}

bool
ArmSMMUUnitsAnyStarted(void)
{
    if (g_discovery == NULL) {
        return false;
    }

    for (uint32_t i = 0; i < g_discovery->UnitCount; i++) {
        if (atomic_load(&g_units[i].State) == __ARM_SMMU_BOOT_UNIT_STARTED) {
            return true;
        }
    }
    return false;
}

oserr_t
ArmSMMUUnitsPoll(
    _In_  uint32_t              index,
    _Out_ struct DMAIOMMUUnit** unitOut,
    _Out_ struct DMAIOMMUFault* faults,
    _In_  uint32_t              capacity,
    _Out_ uint32_t*             countOut)
{
    __ArmSMMUBootUnit_t* record;
    int                  state;

    if (unitOut == NULL || faults == NULL || capacity == 0 || countOut == NULL) {
        ERROR("ArmSMMUUnitsPoll: invalid output or capacity %u for unit %u", capacity, index);
        return OS_EINVALPARAMS;
    }

    // Only a started unit is polled. A unit that failed to start keeps its
    // partial hardware state, and devices behind it never got DMA, so it has
    // nothing to report to the DMA layer.
    *countOut = 0;
    if (g_discovery == NULL || index >= g_discovery->UnitCount) {
        return OS_ENOENT;
    }

    record = &g_units[index];
    state = atomic_load(&record->State);
    if (state != __ARM_SMMU_BOOT_UNIT_STARTED) {
        return OS_ENOENT;
    }

    // SMMUv3UnitPoll takes the unit mutex itself and sets *countOut on every
    // return. Its status is passed on unchanged.
    *unitOut = SMMUv3UnitGetBackend(record->Unit);
    return SMMUv3UnitPoll(record->Unit, faults, capacity, countOut);
}
