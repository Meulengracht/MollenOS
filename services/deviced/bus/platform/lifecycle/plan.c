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
 * The dependency plan that every platform device keeps.
 *
 * The plan of a device is decoded from the firmware tree once, when the bus
 * collects its devices. The tree never changes, so the stored plan stays
 * right for the life of the device, and the index of an entry always names
 * the same dependency. Waiting, preparation, and the supply and clock
 * requests of a driver all read the stored plan.
 *
 * That first decode is quiet. Most devices whose plan does not decode have no
 * driver at all, and an error line for each of them at every boot would hide
 * the lines that matter. The decoding error is kept in PlanStatus, and the
 * reason is logged when a driver first needs the plan.
 */

#include <ddk/utils.h>
#include <firmware/tree/decode-log.h>
#include <stdlib.h>
#include <string.h>

#include <bus/platform/records.h>
#include <bus/platform/lifecycle/plan.h>

oserr_t
PlatformPlanCollect(
    _InOut_ struct PlatformEntry* entry)
{
    struct FdtPlatformDependencies plan;
    oserr_t                        status;

    FdtDecodeQuietBegin();
    status = FdtPlatformDependencies(entry->Bus->Tree, entry->Firmware.FirmwareNode, &plan);
    FdtDecodeQuietEnd();

    entry->Plan = NULL;
    entry->PlanCount = 0;
    entry->PlanStatus = status;
    if (status != OS_EOK) {
        TRACE("PlatformPlanCollect: node %u has a plan that does not decode (%u)",
              entry->Firmware.FirmwareNode, status);
        return OS_EOK;
    }

    // Most devices name no dependency at all, and need no storage.
    if (plan.Count == 0) {
        return OS_EOK;
    }

    // Keep only the entries in use. A full plan structure for every device
    // would take about 1.5 KiB each.
    entry->Plan = malloc(plan.Count * sizeof(struct FdtPlatformDependency));
    if (entry->Plan == NULL) {
        ERROR("PlatformPlanCollect: node %u could not store its %u plan entries (%u)",
              entry->Firmware.FirmwareNode, plan.Count, OS_EOOM);
        entry->PlanStatus = OS_EOOM;
        return OS_EOOM;
    }

    memcpy(
        entry->Plan,
        &plan.Entries[0],
        plan.Count * sizeof(struct FdtPlatformDependency)
    );
    entry->PlanCount = plan.Count;
    return OS_EOK;
}

void
PlatformPlanFree(
    _InOut_ struct PlatformEntry* entry)
{
    free(entry->Plan);
    entry->Plan = NULL;
    entry->PlanCount = 0;
    entry->PlanStatus = OS_EOK;
}

oserr_t
PlatformPlanRequire(
    _In_ const struct PlatformEntry* entry)
{
    struct FdtPlatformDependencies discarded;
    oserr_t                        status;

    if (entry->PlanStatus == OS_EOK) {
        return OS_EOK;
    }

    // The first decode was quiet, so nothing has said yet why the plan did
    // not decode. Decode it once more for the error lines. The tree does not
    // change, so the result is the one that was stored.
    status = FdtPlatformDependencies(entry->Bus->Tree, entry->Firmware.FirmwareNode, &discarded);
    if (status != entry->PlanStatus) {
        ERROR("PlatformPlanRequire: node %u plan decoded with %u now, and with %u when it was collected",
              entry->Firmware.FirmwareNode, status, entry->PlanStatus);
    }
    return entry->PlanStatus;
}

oserr_t
PlatformPlanFindOwn(
    _In_  const struct PlatformEntry* entry,
    _In_  PlatformPlanMatchFn         match,
    _In_  void*                       context,
    _Out_ uint32_t*                   index)
{
    oserr_t status;

    status = PlatformPlanRequire(entry);
    if (status != OS_EOK) {
        ERROR("PlatformPlanFindOwn: node %u dependency plan did not decode (%u)",
              entry->Firmware.FirmwareNode, status);
        return status;
    }

    for (uint32_t i = 0; i < entry->PlanCount; i++) {
        if (entry->Plan[i].Consumer != entry->Firmware.FirmwareNode) {
            continue;
        }

        if (match(&entry->Plan[i], context)) {
            *index = i;
            return OS_EOK;
        }
    }
    return OS_ENOENT;
}
