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
 * The connections request of a driver (OSIOCTLREQUEST_DEVICE_CONNECTIONS) for
 * a device of the firmware tree.
 *
 * A connection is an I2C controller that the device's own node names, today
 * in the "ddc" property of an HDMI node. The dependency plan holds one entry
 * for it (FdtPlatformI2c), so the plan answers how many there are, and the
 * controller records (controller/controller.c) answer where to send transfers.
 *
 * The ACPI device bus answers the same request from the _CRS of its devices
 * (bus/acpi/connections.c). The layout of the answer is the same.
 */

#include <ddk/devices/connections.h>
#include <ddk/utils.h>
#include <dependency/consumer/consumer.h>
#include <dependency/controller/controller.h>
#include <dependency/owners.h>

// Counts the I2C controllers that the device's own node names, in plan order.
// node receives the firmware node of the controller at index, and is left as
// it was when index is past the last one.
static uint32_t
__CountControllers(
    _In_    const struct DmDependencyConsumer* consumer,
    _In_    uint32_t                           index,
    _InOut_ uint32_t*                          node)
{
    uint32_t count = 0;

    for (uint32_t i = 0; i < consumer->PlanCount; i++) {
        const struct FdtPlatformDependency* dependency = &consumer->Plan[i];

        if (dependency->Kind != FdtPlatformI2c || dependency->Consumer != consumer->Node) {
            continue;
        }

        if (count == index) {
            *node = dependency->NodeOffset;
        }
        count++;
    }
    return count;
}

// Fills one connection. The tree gives no address, speed or interrupt for it,
// so those fields say "none", and Controller stays empty because it holds an
// ACPI path. The IDs stay UUID_INVALID when no working controller serves the
// node, such as after its driver has ended.
static void
__DescribeController(
    _In_  uint32_t                 node,
    _Out_ struct DeviceConnection* connection)
{
    oserr_t status;

    connection->Kind = DeviceConnectionI2c;
    connection->InterruptIndex = DEVICE_CONNECTION_NO_INTERRUPT;
    connection->ControllerId = UUID_INVALID;
    connection->ControllerDriver = UUID_INVALID;

    DmDependencyLock();
    status = DmControllerI2cTarget(node, &connection->ControllerId, &connection->ControllerDriver);
    DmDependencyUnlock();
    if (status != OS_EOK) {
        TRACE("__DescribeController: I2C controller node %u has no working driver (%u)", node, status);
    }
}

oserr_t
DmConsumerConnections(
    _In_    const struct DmDependencyConsumer* consumer,
    _InOut_ void*                              buffer,
    _In_    size_t                             length)
{
    struct DeviceConnectionsRequest* request = buffer;
    struct DeviceConnectionsRequest  answer = { 0 };
    uint32_t                         node = 0;
    oserr_t                          status;

    if (buffer == NULL || length != sizeof(struct DeviceConnectionsRequest)) {
        ERROR("DmConsumerConnections: node %u has an invalid buffer %p length %zu, expected %zu (%u)",
              consumer->Node, buffer, length, sizeof(struct DeviceConnectionsRequest), OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    if (request->Version != DEVICE_CONNECTIONS_VERSION) {
        ERROR("DmConsumerConnections: node %u asks with version %u, expected %u (%u)",
              consumer->Node, request->Version, (uint32_t)DEVICE_CONNECTIONS_VERSION, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    // A plan that did not decode can't say what the device is connected to.
    status = DmConsumerPlanRequire(consumer);
    if (status != OS_EOK) {
        ERROR("DmConsumerConnections: node %u dependency plan did not decode (%u)", consumer->Node, status);
        return status;
    }

    // The interrupt fields stay zero. They count the lines of an ACPI _CRS.
    answer.Version = DEVICE_CONNECTIONS_VERSION;
    answer.Index = request->Index;
    answer.ConnectionCount = __CountControllers(consumer, request->Index, &node);
    if (request->Index != DEVICE_CONNECTIONS_DEVICE) {
        if (request->Index >= answer.ConnectionCount) {
            TRACE("DmConsumerConnections: node %u has %u connections, connection %u was asked for",
                  consumer->Node, answer.ConnectionCount, request->Index);
            return OS_ENOENT;
        }
        __DescribeController(node, &answer.Connection);
    }
    *request = answer;
    return OS_EOK;
}
