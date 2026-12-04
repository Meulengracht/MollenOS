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

// One unit from the discovery table. Unit is set from PENDING on.
typedef struct __ArmSMMUBootUnit {
    enum __ArmSMMUBootUnitState State;
    SMMUv3Unit_t*               Unit;
} __ArmSMMUBootUnit_t;

// The decoded IORT, kept for the whole boot. It is written once on the boot
// core before secondary cores and threads can read it. The unit records are
// written by discovery on the boot core and then by ArmSMMUUnitsStart on the
// start thread. Other threads only read them after the start wait has seen
// that start finished, so they need no lock.
static ArmSMMUDiscovery_t* g_discovery;
static __ArmSMMUBootUnit_t g_units[ARM_SMMU_MAX_UNITS];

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

    record->State = __ARM_SMMU_BOOT_UNIT_PENDING;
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
        if (g_units[i].State == __ARM_SMMU_BOOT_UNIT_PENDING) {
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

        if (record->State != __ARM_SMMU_BOOT_UNIT_PENDING) {
            continue;
        }

        startStatus = SMMUv3UnitStart(record->Unit);
        if (startStatus != OS_EOK) {
            record->State = __ARM_SMMU_BOOT_UNIT_START_FAILED;
            ERROR("ArmSMMUUnitsStart: starting the SMMU at %llx failed, devices behind it get no DMA: %u",
                  (unsigned long long)registerBase, startStatus);
            continue;
        }

        record->State = __ARM_SMMU_BOOT_UNIT_STARTED;
        DEBUG("ArmSMMUUnitsStart: SMMU at %llx started", (unsigned long long)registerBase);
    }
}
