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
 * The requests of a device's driver that reach the dependencies of the
 * device: its stage, its reset, its clocks and supplies, the reset of the
 * PHY of an Ethernet MAC, and the two controller requests.
 *
 * Every bus whose devices have a dependency plan passes these requests to
 * DmConsumerRequest, so a device answers them the same way on each bus. What
 * a bus adds is in struct DmConsumerRequestRules (consumer.h): its stage
 * checks, the kinds of controller its devices may work as, whether it is
 * shutting down, and how it releases its waiting devices.
 *
 * Two states refuse requests here, each with OS_EBUSY:
 * - A bus that is shutting down serves only the requests that give something
 *   back or change nothing: DeviceStop, a controller disable, a clock rate
 *   read and a supply request.
 * - A device whose last PHY reset failed counts as not prepared. It can be
 *   stopped, and prepared again, which stops it first.
 */

//#define __TRACE

#include <ddk/devices/controller.h>
#include <ddk/devices/ethernet.h>
#include <ddk/utils.h>
#include <dependency/consumer/consumer.h>
#include <dependency/controller/controller.h>
#include <dependency/owners.h>
#include <firmware/bindings/ethernet.h>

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

// Refuses a request for a device whose last PHY reset failed. Its PHY may
// still be held in reset, so the device counts as not prepared until its
// driver stops it.
static oserr_t
__RequireWorkingPhy(
    _In_ const struct DmDependencyConsumer* consumer,
    _In_ uuid_t                             deviceId,
    _In_ const char*                        request)
{
    if (!DmPhyResetHasFailed(consumer)) {
        return OS_EOK;
    }

    TRACE("__RequireWorkingPhy: device %u %s after a failed PHY reset (%u)",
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

// Stops a device: releases its dependencies, and then ends its use of the
// reset line of its PHY. A device stays a user of that line until its clocks
// are released. A failed release keeps what is left for the next stop.
static oserr_t
__RequestStop(
    _InOut_ struct DmDependencyConsumer*         consumer,
    _In_    uuid_t                               principal,
    _In_    const struct DmConsumerRequestRules* rules)
{
    oserr_t status;

    // DmConsumerSetStage logs its own failures.
    status = DmConsumerSetStage(consumer, principal, DeviceStop, &rules->Stage);
    if (status != OS_EOK) {
        return status;
    }

    DmPhyResetRelease(consumer);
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
    if (stage == DeviceStop) {
        return __RequestStop(consumer, principal, rules);
    }

    status = __RequireRunningBus(rules, deviceId, "stage request");
    if (status != OS_EOK) {
        return status;
    }

    // A failed PHY reset left the device unusable. It cannot start, and a
    // new prepare first undoes the old one, the reset line included.
    if (DmPhyResetHasFailed(consumer)) {
        if (stage == DeviceStart) {
            TRACE("__RequestStage: device %u start after a failed PHY reset (%u)", deviceId, OS_EBUSY);
            return OS_EBUSY;
        }

        if (stage == DevicePrepare) {
            status = __RequestStop(consumer, principal, rules);
            if (status != OS_EOK) {
                return status;
            }
        }
    }

    // DmConsumerSetStage logs its own failures.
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

    status = __RequireWorkingPhy(consumer, deviceId, "device reset");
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

// Handles a clock rate read. The answer comes from the owner of the clock,
// or from the firmware description of a fixed clock.
static oserr_t
__RequestClockRate(
    _InOut_ struct DmDependencyConsumer* consumer,
    _In_    uuid_t                       deviceId,
    _In_    uuid_t                       principal,
    _InOut_ void*                        buffer,
    _In_    size_t                       length)
{
    oserr_t status;

    status = __RequireWorkingPhy(consumer, deviceId, "clock rate request");
    if (status != OS_EOK) {
        return status;
    }

    // DmConsumerClockRate logs its own failures.
    return DmConsumerClockRate(consumer, principal, buffer, length);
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

    status = __RequireWorkingPhy(consumer, deviceId, "minimum clock rate request");
    if (status != OS_EOK) {
        return status;
    }

    // DmConsumerClockMinRate logs its own failures.
    return DmConsumerClockMinRate(consumer, principal, buffer, length);
}

// Handles a supply request. It stays available while the bus shuts down, so
// a driver that runs a supply itself can still switch it off.
static oserr_t
__RequestSupply(
    _InOut_ struct DmDependencyConsumer* consumer,
    _In_    uuid_t                       deviceId,
    _In_    uuid_t                       principal,
    _InOut_ void*                        buffer,
    _In_    size_t                       length)
{
    oserr_t status;

    status = __RequireWorkingPhy(consumer, deviceId, "supply request");
    if (status != OS_EOK) {
        return status;
    }

    // DmConsumerSupplyControl logs its own failures.
    return DmConsumerSupplyControl(consumer, principal, buffer, length);
}

// Handles DeviceControllerEnable and DeviceControllerDisable. A kind that the
// bus does not allow is refused before the controller layer is asked. An
// enable is refused while the bus shuts down. A disable is not, so a driver
// can still give its controller back. After a successful enable, the devices
// that waited for the new owners go to their drivers: first the ones of this
// bus, then the ones of every other bus, from a job of their own.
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

    // DmControllerControl logs its own failures.
    status = DmControllerControl(consumer, deviceId, principal, request, buffer, length);
    if (status != OS_EOK) {
        return status;
    }

    // Both releases only queue jobs, so no waiting device is bound before
    // this request has answered.
    if (request == OSIOCTLREQUEST_CONTROLLER_ENABLE) {
        rules->ReleaseWaiting(rules->Bus);
        DmWaitingNotifyOtherBuses(rules->Bus);
    }
    return OS_EOK;
}

// Pulses the reset line of the PHY of a prepared Ethernet MAC for its
// driver. The line is the one the firmware node of the MAC names, on any
// GPIO controller that works. Call without the dependency lock:
// DmPhyResetPulse takes it for each GPIO request and not across its waits.
static oserr_t
__RequestPhyReset(
    _InOut_ struct DmDependencyConsumer*         consumer,
    _In_    uuid_t                               deviceId,
    _In_    uuid_t                               principal,
    _In_    const void*                          buffer,
    _In_    size_t                               length,
    _In_    const struct DmConsumerRequestRules* rules)
{
    struct DeviceEthernetConfiguration configuration;
    oserr_t                            status;

    status = __RequireRunningBus(rules, deviceId, "PHY reset");
    if (status != OS_EOK) {
        return status;
    }

    status = __CheckReservedWord(consumer, "PHY reset", buffer, length);
    if (status != OS_EOK) {
        return status;
    }

    // DmConsumerRequirePreparedBy logs why a request is refused.
    status = DmConsumerRequirePreparedBy(consumer, principal, "PHY reset");
    if (status != OS_EOK) {
        return status;
    }

    status = __RequireWorkingPhy(consumer, deviceId, "PHY reset");
    if (status != OS_EOK) {
        return status;
    }

    status = FdtEthernetConfiguration(consumer->Tree, consumer->Node, &configuration);
    if (status != OS_EOK) {
        ERROR("__RequestPhyReset: node %u Ethernet configuration could not be read (%u)",
              consumer->Node, status);
        return status;
    }

    // A MAC without a reset line has nothing to pulse. This is a normal setup.
    if (!configuration.Reset.GpioPresent) {
        TRACE("__RequestPhyReset: device %u has no PHY reset line", deviceId);
        return OS_EOK;
    }

    // DmPhyResetPulse logs its own failures.
    return DmPhyResetPulse(consumer, &configuration.Reset);
}

// Sorts a request that runs with the dependency lock held to its handler.
static oserr_t
__RequestLocked(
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
            return __RequestClockRate(consumer, deviceId, principal, buffer, length);
        case OSIOCTLREQUEST_CLOCK_MIN_RATE:
            return __RequestClockMinRate(consumer, deviceId, principal, buffer, length, rules);
        case OSIOCTLREQUEST_SUPPLY_CONTROL:
            return __RequestSupply(consumer, deviceId, principal, buffer, length);
        case OSIOCTLREQUEST_CONTROLLER_ENABLE:
        case OSIOCTLREQUEST_CONTROLLER_DISABLE:
            return __RequestController(consumer, deviceId, principal, request, buffer, length, rules);
        default:
            TRACE("__RequestLocked: device %u request 0x%x is not supported", deviceId, request);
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

    // The pulse of a PHY reset waits for milliseconds. It takes the
    // dependency lock itself, only around each GPIO request.
    if (request == OSIOCTLREQUEST_ETHERNET_PHY_RESET) {
        return __RequestPhyReset(consumer, deviceId, principal, buffer, length, rules);
    }

    // Preparing or stopping a device may have ended a controller whose
    // driver stopped answering. Such a record is freed once its last user is
    // gone, so every request collects them before the lock is given back.
    DmDependencyLock();
    status = __RequestLocked(consumer, deviceId, principal, request, buffer, length, rules);
    DmControllerCollect();
    DmDependencyUnlock();
    return status;
}
