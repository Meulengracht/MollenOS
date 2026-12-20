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
 * Clock requests from the driver of a device: the rate read and the minimum
 * rate request.
 *
 * A driver names a clock by its position in the device's "clocks" property.
 * The position is resolved to an entry of the device's dependency plan, and
 * only entries that come from the device's own node count. Clocks of parent
 * buses or linked nodes are not the driver's to control.
 *
 * DmHandleIoctl has already checked that the caller is the device's driver.
 */

#include <ddk/devices/clock.h>
#include <ddk/utils.h>

#include <dependency/consumer/consumer.h>

// Counts the device's own clock entries until the requested position.
struct __ClockPosition {
    uint32_t Position;
    uint32_t Seen;
};

static int
__ClockAtPosition(
    _In_ const struct FdtPlatformDependency* dependency,
    _In_ void*                               context)
{
    struct __ClockPosition* clock = context;

    if (dependency->Kind != FdtPlatformClock) {
        return 0;
    }
    return clock->Seen++ == clock->Position;
}

static oserr_t
__ClockEntryFind(
    _In_  struct DmDependencyConsumer*  consumer,
    _In_  uint32_t                      position,
    _Out_ uint32_t*                     index,
    _Out_ struct FdtPlatformDependency* dependency)
{
    struct __ClockPosition clock = { .Position = position, .Seen = 0 };
    oserr_t                status;

    // The plan lists the device's "clocks" entries in property order, after
    // the entries of its parent buses.
    status = DmConsumerPlanFindOwn(consumer, __ClockAtPosition, &clock, index);
    if (status != OS_EOK) {
        return status;
    }
    *dependency = consumer->Plan[*index];
    return OS_EOK;
}

oserr_t
DmConsumerClockRate(
    _InOut_ struct DmDependencyConsumer* consumer,
    _In_    uuid_t                       principal,
    _InOut_ void*                        buffer,
    _In_    size_t                       length)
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
        ERROR("DmConsumerClockRate: node %u has an invalid request %p length %zu (%u)",
              consumer->Node, buffer, length, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    status = DmConsumerRequirePreparedBy(consumer, principal, "clock rate request");
    if (status != OS_EOK) {
        return status;
    }

    status = __ClockEntryFind(consumer, request->Index, &index, &clock);
    if (status != OS_EOK) {
        WARNING("DmConsumerClockRate: node %u has no clock %u (%u)",
                consumer->Node, request->Index, status);
        return status;
    }

    // A fixed clock has no owner. Its rate is in the firmware description,
    // which the plan decoder has already checked.
    if (clock.Fixed) {
        node = FdtTreeNode(consumer->Tree, clock.NodeOffset);
        if (node == NULL) {
            ERROR("DmConsumerClockRate: node %u fixed clock %u is not in the firmware tree (%u)",
                  consumer->Node, clock.NodeOffset, OS_ENOENT);
            return OS_ENOENT;
        }

        status = FdtFixedClockRate(&node->View, &frequency);
        if (status != OS_EOK) {
            ERROR("DmConsumerClockRate: node %u fixed clock %u has no rate (%u)",
                  consumer->Node, clock.NodeOffset, status);
            return status;
        }
        request->Rate = frequency;
        return OS_EOK;
    }

    status = DmConsumerPreparedClockRate(consumer, principal, index, &rate);
    if (status != OS_EOK) {
        WARNING("DmConsumerClockRate: node %u clock %u could not be read (%u)",
                consumer->Node, request->Index, status);
        return status;
    }
    request->Rate = rate;
    return OS_EOK;
}

oserr_t
DmConsumerClockMinRate(
    _InOut_ struct DmDependencyConsumer* consumer,
    _In_    uuid_t                       principal,
    _InOut_ void*                        buffer,
    _In_    size_t                       length)
{
    struct DeviceClockRequest*   request = buffer;
    struct FdtPlatformDependency clock;
    uint32_t                     index;
    uint64_t                     rate;
    oserr_t                      status;

    // Rate is the asked rate here. Zero asks for nothing.
    if (buffer == NULL || length != sizeof(struct DeviceClockRequest) ||
        request->Reserved != 0 || request->Rate == 0) {
        ERROR("DmConsumerClockMinRate: node %u has an invalid request %p length %zu (%u)",
              consumer->Node, buffer, length, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    status = DmConsumerRequirePreparedBy(consumer, principal, "clock minimum rate request");
    if (status != OS_EOK) {
        return status;
    }

    status = __ClockEntryFind(consumer, request->Index, &index, &clock);
    if (status != OS_EOK) {
        WARNING("DmConsumerClockMinRate: node %u has no clock %u (%u)",
                consumer->Node, request->Index, status);
        return status;
    }

    // A fixed clock has no owner, and its rate cannot change.
    if (clock.Fixed) {
        WARNING("DmConsumerClockMinRate: node %u clock %u is a fixed clock (%u)",
                consumer->Node, request->Index, OS_ENOTSUPPORTED);
        return OS_ENOTSUPPORTED;
    }

    status = DmConsumerPreparedClockSetMinRate(consumer, principal, index, request->Rate, &rate);
    if (status != OS_EOK) {
        WARNING("DmConsumerClockMinRate: node %u clock %u could not be raised to %llu Hz (%u)",
                consumer->Node, request->Index, (unsigned long long)request->Rate, status);
        return status;
    }
    request->Rate = rate;
    return OS_EOK;
}
