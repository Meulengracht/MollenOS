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
 * The GPIO line request of a driver (OSIOCTLREQUEST_GPIO_LINE): a driver
 * makes a line an output, sets its level or reads it, for a line that its
 * device's own node or a node below it names. See "GPIO lines of a driver"
 * in consumer.h and ddk/devices/gpio-line.h.
 */

#include <ddk/devices/gpio-line.h>
#include <ddk/utils.h>
#include <dependency/consumer/consumer.h>
#include <dependency/controller/gpio.h>
#include <dependency/owners.h>
#include <dependency/owners/regulator.h>
#include <firmware/bindings/gpio.h>
#include <firmware/tree/node.h>
#include <string.h>

/**
 * @brief Whether the search has passed the node a request names.
 */
enum __GpioLineSearchState {
    __GpioLineNodeMissing,
    __GpioLineNodeFound
};

/**
 * @brief The node a request names, found in the device's node set.
 * Index is the index the request gives. Node, Enabled and Hog are valid once
 * State is __GpioLineNodeFound.
 */
struct __GpioLineSearch {
    uint32_t                   Index;
    enum __GpioLineSearchState State;
    uint32_t                   Node;
    int                        Enabled;
    int                        Hog;
};

// The FdtNodeSetFn of the search: notes the node at the asked index.
static oserr_t
__GpioLineVisit(
    _In_ const struct FdtResources* node,
    _In_ uint32_t                   level,
    _In_ uint32_t                   index,
    _In_ uint32_t                   parent,
    _In_ void*                      context)
{
    struct __GpioLineSearch* search = context;
    uint32_t                 length;

    _CRT_UNUSED(level);
    _CRT_UNUSED(parent);

    if (index != search->Index) {
        return OS_EOK;
    }

    search->State = __GpioLineNodeFound;
    search->Node = node->NodeOffset;
    search->Enabled = !node->Disabled && !node->ParentDisabled;
    search->Hog = FdtProperty(&node->View, "gpio-hog", &length) != NULL;
    return OS_EOK;
}

// Tells whether a property names GPIO lines with phandles: "gpios", or a
// name that ends in "-gpios". The same rule as the plan's.
static int
__GpioLineIsProperty(
    _In_ const char* name)
{
    size_t length = strlen(name);

    return !strcmp(name, "gpios") || (length > 6 && !strcmp(name + length - 6, "-gpios"));
}

// Checks the request itself, before anything about the device is looked at.
static oserr_t
__GpioLineCheckRequest(
    _In_ const struct DmDependencyConsumer*  consumer,
    _In_ const struct DeviceGpioLineRequest* request,
    _In_ size_t                              length)
{
    if (request == NULL || length != sizeof(struct DeviceGpioLineRequest) ||
        request->Version != DEVICE_GPIO_LINE_VERSION) {
        ERROR("__GpioLineCheckRequest: node %u has an invalid request %p length %zu version %u (%u)",
              consumer->Node, request, length, request != NULL ? request->Version : 0, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    if (request->Depth > DEVICE_FIRMWARE_NODE_MAX_DEPTH) {
        ERROR("__GpioLineCheckRequest: node %u asks for depth %u, the limit is %u (%u)",
              consumer->Node, request->Depth, DEVICE_FIRMWARE_NODE_MAX_DEPTH, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    if (memchr(&request->Property[0], 0, sizeof(request->Property)) == NULL ||
        !__GpioLineIsProperty(&request->Property[0])) {
        ERROR("__GpioLineCheckRequest: node %u names a property that is no GPIO line property (%u)",
              consumer->Node, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    switch (request->Operation) {
        case DeviceGpioLineOutput:
        case DeviceGpioLineSetLevel:
            if (request->Level > DEVICE_GPIO_LINE_ASSERTED) {
                ERROR("__GpioLineCheckRequest: node %u asks for level %u (%u)",
                      consumer->Node, request->Level, OS_EINVALPARAMS);
                return OS_EINVALPARAMS;
            }
            return OS_EOK;
        case DeviceGpioLineGetLevel:
            return OS_EOK;
        default:
            ERROR("__GpioLineCheckRequest: node %u asks for operation %u (%u)",
                  consumer->Node, request->Operation, OS_EINVALPARAMS);
            return OS_EINVALPARAMS;
    }
}

// Finds the node that the request names, and the line that its property
// entry names. The node must be in the device's node set at the request's
// depth, and enabled.
static oserr_t
__GpioLineFind(
    _In_  const struct DmDependencyConsumer*  consumer,
    _In_  const struct DeviceGpioLineRequest* request,
    _Out_ uint32_t*                           node,
    _Out_ struct FdtGpioLine*                 line)
{
    struct __GpioLineSearch search = {
        .Index = request->NodeIndex,
        .State = __GpioLineNodeMissing
    };
    oserr_t                 status;

    // FdtNodeSetVisit logs a malformed node of the set.
    status = FdtNodeSetVisit(consumer->Tree, consumer->Node, request->Depth, __GpioLineVisit, &search, NULL);
    if (status != OS_EOK) {
        ERROR("__GpioLineFind: node %u set at depth %u could not be walked (%u)",
              consumer->Node, request->Depth, status);
        return status;
    }

    if (search.State != __GpioLineNodeFound || !search.Enabled) {
        ERROR("__GpioLineFind: node %u has no enabled node %u at depth %u (%u)",
              consumer->Node, request->NodeIndex, request->Depth, OS_ENOENT);
        return OS_ENOENT;
    }

    // The "gpios" of a hog holds lines of its parent without a phandle.
    if (search.Hog) {
        ERROR("__GpioLineFind: node %u of node %u is a GPIO hog, which names no line to set (%u)",
              search.Node, consumer->Node, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    status = FdtGpioReference(consumer->Tree, search.Node, &request->Property[0], request->Entry, line);
    if (status != OS_EOK) {
        ERROR("__GpioLineFind: node %u has no usable entry %u in %s (%u)",
              search.Node, request->Entry, &request->Property[0], status);
        return status;
    }
    *node = search.Node;
    return OS_EOK;
}

// Sends the operation to the line's controller, with the active-low flag of
// the line applied. The device holds the line's entry, so it is a GPIO user
// of the controller and the record stays while the request is out.
static oserr_t
__GpioLineSend(
    _InOut_ struct DeviceGpioLineRequest* request,
    _In_    const struct FdtGpioLine*     line)
{
    uint32_t activeLow = (line->Flags & FDT_GPIO_ACTIVE_LOW) ? 1U : 0U;
    uint32_t level;
    oserr_t  status;

    switch (request->Operation) {
        case DeviceGpioLineOutput:
            return DmGpioSetDirection(line->Controller, line->Line, DM_GPIO_OUTPUT, request->Level ^ activeLow);
        case DeviceGpioLineSetLevel:
            return DmGpioSetValue(line->Controller, line->Line, request->Level ^ activeLow);
        default:
            status = DmGpioGetValue(line->Controller, line->Line, &level);
            if (status == OS_EOK) {
                request->Level = level ^ activeLow;
            }
            return status;
    }
}

// Steps:
// 1. Check the request, and that the bus is not shutting down.
// 2. Find the node and the line (__GpioLineFind).
// 3. Refuse a line that a regulator drives.
// 4. Check that the caller prepared the device and that the device holds the
//    line's entry of its plan (DmConsumerPreparedGpioLine).
// 5. Send the operation.
// Every check runs before the controller is asked. No lock is held across
// the request: the dependency lock only for the regulator check, and the
// controller's operation lock only inside the DmGpio* call.
oserr_t
DmConsumerGpioLine(
    _InOut_ struct DmDependencyConsumer*         consumer,
    _In_    uuid_t                               deviceId,
    _In_    uuid_t                               principal,
    _InOut_ void*                                buffer,
    _In_    size_t                               length,
    _In_    const struct DmConsumerRequestRules* rules)
{
    struct DeviceGpioLineRequest* request = buffer;
    struct FdtGpioLine            line;
    uint32_t                      node;
    int                           regulator;
    oserr_t                       status;

    status = __GpioLineCheckRequest(consumer, request, length);
    if (status != OS_EOK) {
        return status;
    }

    if (rules->IsShuttingDown != NULL && rules->IsShuttingDown(rules->Bus)) {
        TRACE("DmConsumerGpioLine: device %u GPIO line request while its bus is shutting down (%u)",
              deviceId, OS_EBUSY);
        return OS_EBUSY;
    }

    status = __GpioLineFind(consumer, request, &node, &line);
    if (status != OS_EOK) {
        return status;
    }

    DmDependencyLock();
    regulator = DmRegulatorDrivesLine(line.Controller, line.Line);
    DmDependencyUnlock();
    if (regulator) {
        ERROR("DmConsumerGpioLine: device %u line %u of controller %u (%s of node %u) is driven by a regulator (%u)",
              deviceId, line.Line, line.Controller, &request->Property[0], node, OS_EPERMISSIONS);
        return OS_EPERMISSIONS;
    }

    // DmConsumerPreparedGpioLine logs a line that is no dependency.
    status = DmConsumerPreparedGpioLine(consumer, principal, node, &request->Property[0], line.Controller, line.Line);
    if (status != OS_EOK) {
        return status;
    }

    // To a driver, OS_ENOTSUPPORTED from this request means a bus without
    // GPIO lines, such as the ACPI device bus. A controller driver that fails
    // the request with that code has failed, so DmOwnerDriverResult reports
    // OS_EDEVFAULT.
    status = __GpioLineSend(request, &line);
    if (status != OS_EOK) {
        status = DmOwnerDriverResult(status);
        ERROR("DmConsumerGpioLine: device %u operation %u on line %u of controller %u failed (%u)",
              deviceId, request->Operation, line.Line, line.Controller, status);
    }
    return status;
}
