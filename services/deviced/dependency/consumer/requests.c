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
 * The requests of a device's driver that are answered from the consumer
 * record of the device. Most of them reach its dependencies: its stage, its
 * reset, its clocks and supplies, its GPIO lines, its connections, and the two
 * controller requests. The firmware node request reads the tree node of the
 * record.
 *
 * Every bus whose devices have a dependency plan passes these requests to
 * DmConsumerRequest, so a device answers them the same way on each bus. What
 * a bus adds is in struct DmConsumerRequestRules (consumer.h): its stage
 * checks, the kinds of controller its devices may work as, whether it is
 * shutting down, and how it releases its waiting devices.
 *
 * The request gate (DmConsumerRequestBegin and DmConsumerRequestEnd) marks a
 * device busy while one request of its driver runs, so that request can run
 * without the bus lock. See the locking rule in consumer.h.
 *
 * DmConsumerDriverLost is the cleanup after the process of a device's driver
 * has ended. It goes through the same gate.
 *
 * A bus that is shutting down refuses requests here with OS_EBUSY. It serves
 * only the requests that give something back or change nothing: DeviceStop,
 * a controller disable, a clock rate read, a supply request, a connections
 * request and a firmware node request.
 */

//#define __TRACE

#include <ddk/devices/controller.h>
#include <ddk/utils.h>
#include <dependency/consumer/consumer.h>
#include <dependency/controller/controller.h>
#include <dependency/owners.h>
#include <firmware/tree/node.h>
#include <string.h>

// Refuses a request while the bus of the device shuts down. A bus without
// the rule never shuts down under its devices.
static oserr_t
__RequireRunningBus(
    _In_ const struct DmConsumerRequestRules* rules,
    _In_ uuid_t                               deviceId,
    _In_ const char*                          request)
{
    if (rules->IsShuttingDown == NULL || !rules->IsShuttingDown(rules->Bus)) {
        return OS_EOK;
    }

    TRACE("__RequireRunningBus: device %u %s while its bus is shutting down (%u)",
          deviceId, request, OS_EBUSY);
    return OS_EBUSY;
}

// Checks the argument of a request that carries one reserved word, which
// must be zero.
static oserr_t
__CheckReservedWord(
    _In_ const struct DmDependencyConsumer* consumer,
    _In_ const char*                        request,
    _In_ const void*                        buffer,
    _In_ size_t                             length)
{
    if (buffer == NULL || length != sizeof(uint32_t) || *(const uint32_t*)buffer != 0) {
        ERROR("__CheckReservedWord: node %u %s has an invalid argument %p length %zu (%u)",
              consumer->Node, request, buffer, length, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

// Handles DevicePrepare, DeviceStart and DeviceStop. A stop stays available
// while the bus shuts down, so a driver can give its setup back.
static oserr_t
__RequestStage(
    _InOut_ struct DmDependencyConsumer*         consumer,
    _In_    uuid_t                               deviceId,
    _In_    uuid_t                               principal,
    _In_    const void*                          buffer,
    _In_    size_t                               length,
    _In_    const struct DmConsumerRequestRules* rules)
{
    enum DeviceStage stage;
    oserr_t          status;

    if (buffer == NULL || length != sizeof(enum DeviceStage)) {
        ERROR("__RequestStage: node %u has an invalid stage buffer %p length %zu (%u)",
              consumer->Node, buffer, length, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    stage = *(const enum DeviceStage*)buffer;
    if (stage != DeviceStop) {
        status = __RequireRunningBus(rules, deviceId, "stage request");
        if (status != OS_EOK) {
            return status;
        }
    }

    // DmConsumerSetStage logs its own failures. A failed stop keeps what is
    // left for the next stop.
    return DmConsumerSetStage(consumer, principal, stage, &rules->Stage);
}

// Handles a device reset: the reset entries of the device's own node are
// released and acquired again.
static oserr_t
__RequestDeviceReset(
    _InOut_ struct DmDependencyConsumer*         consumer,
    _In_    uuid_t                               deviceId,
    _In_    uuid_t                               principal,
    _In_    const void*                          buffer,
    _In_    size_t                               length,
    _In_    const struct DmConsumerRequestRules* rules)
{
    oserr_t status;

    status = __CheckReservedWord(consumer, "device reset", buffer, length);
    if (status != OS_EOK) {
        return status;
    }

    status = __RequireRunningBus(rules, deviceId, "device reset");
    if (status != OS_EOK) {
        return status;
    }

    // No idle check on purpose: a device keeps its DMA context and its
    // interrupt lines over a reset. The stop path keeps its own check.
    status = DmConsumerReset(consumer, principal);
    if (status != OS_EOK) {
        WARNING("__RequestDeviceReset: node %u reset failed (%u)", consumer->Node, status);
        return status;
    }
    return OS_EOK;
}

// Handles a minimum clock rate request, which may make a clock faster.
static oserr_t
__RequestClockMinRate(
    _InOut_ struct DmDependencyConsumer*         consumer,
    _In_    uuid_t                               deviceId,
    _In_    uuid_t                               principal,
    _InOut_ void*                                buffer,
    _In_    size_t                               length,
    _In_    const struct DmConsumerRequestRules* rules)
{
    oserr_t status;

    status = __RequireRunningBus(rules, deviceId, "minimum clock rate request");
    if (status != OS_EOK) {
        return status;
    }

    // DmConsumerClockMinRate logs its own failures.
    return DmConsumerClockMinRate(consumer, principal, buffer, length);
}

// Handles DeviceControllerEnable and DeviceControllerDisable. A kind that the
// bus does not allow is refused before the controller layer is asked. An
// enable is refused while the bus shuts down. A disable is not, so a driver
// can still give its controller back. DmConsumerRequest releases the devices
// that waited for the new owners after a successful enable.
static oserr_t
__RequestController(
    _InOut_ struct DmDependencyConsumer*         consumer,
    _In_    uuid_t                               deviceId,
    _In_    uuid_t                               principal,
    _In_    enum OSIOCtlRequest                  request,
    _In_    void*                                buffer,
    _In_    size_t                               length,
    _In_    const struct DmConsumerRequestRules* rules)
{
    const struct DeviceControllerRequest* body = buffer;
    uint32_t                              refused;
    oserr_t                               status;

    if (buffer == NULL || length != sizeof(struct DeviceControllerRequest)) {
        ERROR("__RequestController: node %u has an invalid buffer %p length %zu (%u)",
              consumer->Node, buffer, length, OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    // A bit that names no kind at all is left to DmControllerControl, which
    // answers OS_EINVALPARAMS for it.
    refused = body->Kinds & DM_CONTROLLER_KNOWN_KINDS & ~rules->ControllerKinds;
    if (refused != 0) {
        ERROR("__RequestController: node %u can't work as a controller of kinds 0x%x on its bus (%u)",
              consumer->Node, refused, OS_ENOTSUPPORTED);
        return OS_ENOTSUPPORTED;
    }

    if (request == OSIOCTLREQUEST_CONTROLLER_ENABLE) {
        status = __RequireRunningBus(rules, deviceId, "controller enable");
        if (status != OS_EOK) {
            return status;
        }
    }

    // DmControllerControl logs its own failures. It needs the dependency
    // lock, and gives it back only for the requests to the driver that a
    // disable may make.
    DmDependencyLock();
    status = DmControllerControl(consumer, deviceId, principal, request, buffer, length);
    DmDependencyUnlock();
    return status;
}

// Copies one window of the description of the device's own firmware node to
// the driver, with the nodes below it down to the depth the driver asks for.
// The request names no node, so a driver can't read outside its own node. This
// reads firmware data only, so it needs no prepared device and no lock, and is
// served while the bus shuts down. The driver decodes the bindings itself.
static oserr_t
__RequestFirmwareNode(
    _In_    const struct DmDependencyConsumer* consumer,
    _In_    uuid_t                             deviceId,
    _InOut_ void*                              buffer,
    _In_    size_t                             length)
{
    struct DeviceFirmwareNodeRequest* request = buffer;
    oserr_t                           status;

    if (buffer == NULL || length != sizeof(struct DeviceFirmwareNodeRequest)) {
        ERROR("__RequestFirmwareNode: device %u node %u has an invalid buffer %p length %zu, expected %zu (%u)",
              deviceId, consumer->Node, buffer, length, sizeof(struct DeviceFirmwareNodeRequest),
              OS_EINVALPARAMS);
        return OS_EINVALPARAMS;
    }

    // The answer goes back in the same buffer. Clear what the driver sent,
    // so bytes past the copied window are zero. FdtNodeDescriptionRead
    // refuses a depth above DEVICE_FIRMWARE_NODE_MAX_DEPTH.
    memset(&request->Data[0], 0, sizeof(request->Data));
    status = FdtNodeDescriptionRead(
        consumer->Tree,
        consumer->Node,
        request->Depth,
        request->Offset,
        &request->Data[0],
        sizeof(request->Data),
        &request->Length,
        &request->Count
    );
    if (status != OS_EOK) {
        ERROR("__RequestFirmwareNode: device %u node %u description at depth %u and offset %u could not be "
              "read (%u)", deviceId, consumer->Node, request->Depth, request->Offset, status);
    }
    return status;
}

// Sorts a request to its handler. Runs without the dependency lock: each
// handler takes it for the short sections that need it.
static oserr_t
__RequestDependencies(
    _InOut_ struct DmDependencyConsumer*         consumer,
    _In_    uuid_t                               deviceId,
    _In_    uuid_t                               principal,
    _In_    enum OSIOCtlRequest                  request,
    _InOut_ void*                                buffer,
    _In_    size_t                               length,
    _In_    const struct DmConsumerRequestRules* rules)
{
    switch (request) {
        case OSIOCTLREQUEST_DEVICE_SET_STAGE:
            return __RequestStage(consumer, deviceId, principal, buffer, length, rules);
        case OSIOCTLREQUEST_DEVICE_RESET:
            return __RequestDeviceReset(consumer, deviceId, principal, buffer, length, rules);
        case OSIOCTLREQUEST_CLOCK_RATE:
            // The answer comes from the owner of the clock, or from the
            // firmware description of a fixed clock. DmConsumerClockRate
            // logs its own failures.
            return DmConsumerClockRate(consumer, principal, buffer, length);
        case OSIOCTLREQUEST_CLOCK_MIN_RATE:
            return __RequestClockMinRate(consumer, deviceId, principal, buffer, length, rules);
        case OSIOCTLREQUEST_SUPPLY_CONTROL:
            // Stays available while the bus shuts down, so a driver that runs
            // a supply itself can still switch it off. DmConsumerSupplyControl
            // logs its own failures.
            return DmConsumerSupplyControl(consumer, principal, buffer, length);
        case OSIOCTLREQUEST_CONTROLLER_ENABLE:
        case OSIOCTLREQUEST_CONTROLLER_DISABLE:
            return __RequestController(consumer, deviceId, principal, request, buffer, length, rules);
        case OSIOCTLREQUEST_GPIO_LINE:
            // DmConsumerGpioLine logs its own failures.
            return DmConsumerGpioLine(consumer, deviceId, principal, buffer, length, rules);
        case OSIOCTLREQUEST_DEVICE_CONNECTIONS:
            // DmConsumerConnections logs its own failures.
            return DmConsumerConnections(consumer, buffer, length);
        case OSIOCTLREQUEST_FIRMWARE_NODE:
            return __RequestFirmwareNode(consumer, deviceId, buffer, length);
        default:
            TRACE("__RequestDependencies: device %u request 0x%x is not supported", deviceId, request);
            return OS_ENOTSUPPORTED;
    }
}

oserr_t
DmConsumerRequest(
    _InOut_ struct DmDependencyConsumer*         consumer,
    _In_    uuid_t                               deviceId,
    _In_    uuid_t                               principal,
    _In_    enum OSIOCtlRequest                  request,
    _InOut_ void*                                buffer,
    _In_    size_t                               length,
    _In_    const struct DmConsumerRequestRules* rules)
{
    oserr_t status;

    // The requests to owners and drivers run without the dependency lock.
    // Preparing or stopping a device may have ended a controller whose
    // driver stopped answering. Such a record is freed once nothing uses it,
    // so every request collects them afterwards, in a short section under
    // the dependency lock. Collecting sends no request to a driver.
    status = __RequestDependencies(consumer, deviceId, principal, request, buffer, length, rules);
    DmDependencyLock();
    DmControllerCollect();
    DmDependencyUnlock();

    // After an enable, the devices that waited for the new owners go to their
    // drivers: first the ones of this bus, then the ones of every other bus,
    // from a job of their own. The release of this bus takes the bus lock and
    // then the dependency lock, so it runs only after the dependency lock is
    // given back. Both releases only queue jobs, so no waiting device is
    // bound before this request has answered.
    if (status == OS_EOK && request == OSIOCTLREQUEST_CONTROLLER_ENABLE) {
        rules->ReleaseWaiting(rules->Bus);
        DmWaitingNotifyOtherBuses(rules->Bus);
    }
    return status;
}

oserr_t
DmConsumerRequestBegin(
    _InOut_ struct DmDependencyConsumer* consumer,
    _In_    struct usched_mtx*           busLock,
    _In_    struct usched_cnd*           busIdle,
    _In_    DmConsumerBusCheckFn         checkBus,
    _In_    void*                        context)
{
    oserr_t status;

    usched_mtx_lock(busLock);
    for (;;) {
        // The bus may have started its removal while this request waited,
        // so it is asked again after every wait. checkBus logs a refusal. A
        // cleanup has no check, as it must run in every state of the bus.
        if (checkBus != NULL) {
            status = checkBus(context);
            if (status != OS_EOK) {
                usched_mtx_unlock(busLock);
                return status;
            }
        }

        if (consumer->RequestState == DmConsumerIdle) {
            break;
        }

        // Another request of the same driver runs for this device. Wait until
        // it marks the device idle. usched_cnd_wait gives the bus lock back
        // while it waits, and takes it again before it returns.
        TRACE("DmConsumerRequestBegin: node %u waits for the request that runs", consumer->Node);
        usched_cnd_wait(busIdle, busLock);
    }

    consumer->RequestState = DmConsumerBusy;
    usched_mtx_unlock(busLock);
    return OS_EOK;
}

void
DmConsumerRequestEnd(
    _InOut_ struct DmDependencyConsumer* consumer,
    _In_    struct usched_mtx*           busLock,
    _In_    struct usched_cnd*           busIdle)
{
    usched_mtx_lock(busLock);
    if (consumer->RequestState != DmConsumerBusy) {
        ERROR("DmConsumerRequestEnd: node %u ends a request but was not busy", consumer->Node);
    }
    consumer->RequestState = DmConsumerIdle;

    // Requests of other devices of the bus wait on the same condition, so
    // all of them are woken. Each checks its own device again.
    usched_cnd_notify_all(busIdle);
    usched_mtx_unlock(busLock);
}

int
DmConsumerIsBusy(
    _In_ const struct DmDependencyConsumer* consumer)
{
    return consumer->RequestState == DmConsumerBusy;
}

void
DmConsumerDriverLost(
    _InOut_ struct DmDependencyConsumer*         consumer,
    _In_    const struct DmConsumerRequestRules* rules)
{
    oserr_t status;

    status = DmConsumerRequestBegin(consumer, rules->Lock, rules->Idle, NULL, NULL);
    if (status != OS_EOK) {
        ERROR("DmConsumerDriverLost: node %u could not be marked busy, its driver's setup stays (%u)",
              consumer->Node, status);
        return;
    }

    // No more requests go to the ended driver.
    DmDependencyLock();
    DmControllerEnd(consumer);
    DmDependencyUnlock();

    // Both log what they could not release. The interrupts go first, because
    // the preparation is kept while one of them still uses the device.
    rules->ReleaseInterrupts(rules->Stage.Context);
    DmConsumerPreparationEnd(consumer, &rules->Stage);
    DmConsumerRequestEnd(consumer, rules->Lock, rules->Idle);
}
