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
 * Clock requests from the driver of a platform device.
 *
 * A driver names a clock by its position in the device's "clocks" property.
 * The position is resolved to an entry of the device's dependency plan, and
 * only entries that come from the device's own node count. Clocks of parent
 * buses or linked nodes are not the driver's to control.
 *
 * DmHandleIoctl has already checked that the caller is the device's driver.
 * Every function here runs with the platform bus lock held.
 */

#include <ddk/devices/clock.h>
#include <ddk/utils.h>

#include "private.h"
#include "clock.h"
#include "prepare.h"

static oserr_t
__ClockEntryFind(
    _In_  struct PlatformEntry*         entry,
    _In_  uint32_t                      position,
    _Out_ uint32_t*                     index,
    _Out_ struct FdtPlatformDependency* dependency)
{
    struct FdtPlatformDependencies dependencies;
    uint32_t                       seen = 0;
    oserr_t                        status;

    status = FdtPlatformDependencies(entry->Bus->Tree, entry->Firmware.FirmwareNode, &dependencies);
    if (status != OS_EOK) {
        ERROR("__ClockEntryFind: node %u could not build its dependency plan (%u)",
              entry->Firmware.FirmwareNode, status);
        return status;
    }

    // The plan lists the device's "clocks" entries in property order, after
    // the entries of its parent buses.
    for (uint32_t i = 0; i < dependencies.Count; i++) {
        if (dependencies.Entries[i].Kind != FdtPlatformClock ||
            dependencies.Entries[i].Consumer != entry->Firmware.FirmwareNode) {
            continue;
        }

        if (seen++ == position) {
            *index = i;
            *dependency = dependencies.Entries[i];
            return OS_EOK;
        }
    }
    return OS_ENOENT;
}

oserr_t
PlatformClockRate(
    _InOut_ struct PlatformEntry* entry,
    _In_    uuid_t                principal,
    _InOut_ void*                 buffer,
    _In_    size_t                length)
{
    struct DeviceClockRequest*   request = buffer;
    struct FdtPlatformDependency clock;
    const struct FdtResources*   node;
    uint32_t                     index;
    uint32_t                     frequency;
    uint64_t                     rate;
    oserr_t                      status;

    if (buffer == NULL || length != sizeof(struct DeviceClockRequest) ||
        request->Reserved != 0 || request->Rate != 0) {
        ERROR("PlatformClockRate: node %u has an invalid request %p length %zu (%u)",
              entry->Firmware.FirmwareNode, buffer, length, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    if (!PlatformIsPreparedBy(entry, principal)) {
        if (PlatformIsActivationReady(entry)) {
            ERROR("PlatformClockRate: node %u was prepared by another process (%u)",
                  entry->Firmware.FirmwareNode, OS_EPERMISSIONS);
            return OS_EPERMISSIONS;
        }
        WARNING("PlatformClockRate: node %u clock %u is read before preparation (%u)",
                entry->Firmware.FirmwareNode, request->Index, OS_EBUSY);
        return OS_EBUSY;
    }

    status = __ClockEntryFind(entry, request->Index, &index, &clock);
    if (status != OS_EOK) {
        WARNING("PlatformClockRate: node %u has no clock %u (%u)",
                entry->Firmware.FirmwareNode, request->Index, status);
        return status;
    }

    // A fixed clock has no owner. Its rate is in the firmware description,
    // which the plan decoder has already checked.
    if (clock.Fixed) {
        node = FdtTreeNode(entry->Bus->Tree, clock.NodeOffset);
        status = node == NULL ? OS_ENOENT : FdtScalar(&node->View, "clock-frequency", &frequency);
        if (status != OS_EOK) {
            ERROR("PlatformClockRate: node %u fixed clock %u has no rate (%u)",
                  entry->Firmware.FirmwareNode, clock.NodeOffset, status);
            return status;
        }
        request->Rate = frequency;
        return OS_EOK;
    }

    status = PlatformDependencyClockRate(entry, principal, index, &rate);
    if (status != OS_EOK) {
        WARNING("PlatformClockRate: node %u clock %u could not be read (%u)",
                entry->Firmware.FirmwareNode, request->Index, status);
        return status;
    }
    request->Rate = rate;
    return OS_EOK;
}
