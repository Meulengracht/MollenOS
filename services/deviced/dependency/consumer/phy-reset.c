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
 * The reset pulse of an Ethernet PHY through GPIO requests, and the wait for
 * the GPIO controller of the reset line. See "The PHY reset line" in
 * consumer.h.
 */

#include <ddk/utils.h>
#include <dependency/consumer/consumer.h>
#include <dependency/controller/gpio.h>
#include <dependency/owners.h>
#include <firmware/bindings/ethernet.h>
#include <firmware/bindings/gpio.h>
#include <firmware/tree/decode-log.h>
#include <threads.h>

// Waits the given time. A sleep that ends early is continued with the time
// that is left, so the PHY gets the whole pulse.
static oserr_t
__PhyResetDelay(
    _In_ const struct DmDependencyConsumer* consumer,
    _In_ uint32_t                           microseconds)
{
    struct timespec interval = {
        .tv_sec = microseconds / 1000000,
        .tv_nsec = (microseconds % 1000000) * 1000
    };
    struct timespec remaining;
    int             status;

    do {
        status = thrd_sleep(&interval, &remaining);
        if (status == -1) {
            interval = remaining;
        }
    } while (status == -1);

    if (status != 0) {
        ERROR("__PhyResetDelay: %s sleep of %u us failed (%i)", consumer->Name, microseconds, status);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

// Makes the device a user of the line's GPIO controller on its first pulse.
// A later pulse finds it a user already.
static oserr_t
__PhyResetAddUser(
    _InOut_ struct DmDependencyConsumer*      consumer,
    _In_    const struct DeviceEthernetReset* reset)
{
    oserr_t status;

    if (consumer->PhyReset.State != DmPhyResetIdle) {
        return OS_EOK;
    }

    DmDependencyLock();
    status = DmGpioAddUser(reset->Controller);
    DmDependencyUnlock();
    if (status != OS_EOK) {
        ERROR("__PhyResetAddUser: %s reset line controller %u is not a working GPIO controller (%u)",
              consumer->Name, reset->Controller, status);
        return status;
    }

    consumer->PhyReset.State = DmPhyResetPulsed;
    consumer->PhyReset.Controller = reset->Controller;
    return OS_EOK;
}

// Steps:
// 1. Become a user of the line's GPIO controller (first pulse only).
// 2. Set the line to an output at the asserted level, then wait AssertUs.
// 3. Set the released level, then wait DeassertUs.
// Nothing is driven before step 1 has succeeded. After that, a failed step
// leaves the PHY in an unknown state, and the line is marked as failed.
oserr_t
DmPhyResetPulse(
    _InOut_ struct DmDependencyConsumer*      consumer,
    _In_    const struct DeviceEthernetReset* reset)
{
    uint32_t asserted = (reset->Flags & FDT_GPIO_ACTIVE_LOW) ? 0U : 1U;
    uint32_t released = asserted ^ 1U;
    oserr_t  status;

    status = __PhyResetAddUser(consumer, reset);
    if (status != OS_EOK) {
        return status;
    }

    // Setting the direction drives the level at the same time, so the line
    // never shows the released level before the pulse.
    DmDependencyLock();
    status = DmGpioSetDirection(reset->Controller, reset->Pin, DM_GPIO_OUTPUT, asserted);
    DmDependencyUnlock();
    if (status != OS_EOK) {
        ERROR("DmPhyResetPulse: %s reset line %u of controller %u could not be asserted (%u)",
              consumer->Name, reset->Pin, reset->Controller, status);
        goto failed;
    }

    status = __PhyResetDelay(consumer, reset->AssertUs);
    if (status != OS_EOK) {
        goto failed;
    }

    DmDependencyLock();
    status = DmGpioSetValue(reset->Controller, reset->Pin, released);
    DmDependencyUnlock();
    if (status != OS_EOK) {
        ERROR("DmPhyResetPulse: %s reset line %u of controller %u could not be released (%u)",
              consumer->Name, reset->Pin, reset->Controller, status);
        goto failed;
    }

    // The PHY may need time after the reset before it answers on MDIO.
    status = __PhyResetDelay(consumer, reset->DeassertUs);
    if (status != OS_EOK) {
        goto failed;
    }
    return OS_EOK;

failed:
    // A driver that answers OS_ENOTSUPPORTED has failed the request. To the
    // caller that code means a device that has no PHY reset.
    WARNING("DmPhyResetPulse: %s PHY reset failed, the device counts as not prepared until it is stopped",
            consumer->Name);
    consumer->PhyReset.State = DmPhyResetFailed;
    return DmOwnerDriverResult(status);
}

void
DmPhyResetRelease(
    _InOut_ struct DmDependencyConsumer* consumer)
{
    if (consumer->PhyReset.State == DmPhyResetIdle) {
        return;
    }

    DmGpioRemoveUser(consumer->PhyReset.Controller);
    consumer->PhyReset.State = DmPhyResetIdle;
}

int
DmPhyResetHasFailed(
    _In_ const struct DmDependencyConsumer* consumer)
{
    return consumer->PhyReset.State == DmPhyResetFailed;
}

int
DmPhyResetWaits(
    _In_ const struct DmDependencyConsumer* consumer,
    _In_ enum DmWaitingLog                  log)
{
    const struct FdtResources*         controller;
    struct DeviceEthernetConfiguration configuration;
    const char*                        busName = consumer->BusName != NULL ? consumer->BusName : "Platform";
    oserr_t                            status;

    // The description is decoded quietly, as the dependency plan is. A line
    // that does not decode is reported when the driver asks for a reset.
    FdtDecodeQuietBegin();
    status = FdtEthernetConfiguration(consumer->Tree, consumer->Node, &configuration);
    FdtDecodeQuietEnd();
    if (status != OS_EOK) {
        return 0;
    }

    if (!configuration.Reset.GpioPresent || DmGpioIsReady(configuration.Reset.Controller)) {
        return 0;
    }

    controller = FdtTreeNode(consumer->Tree, configuration.Reset.Controller);
    if (log == DmWaitingLogNotice) {
        NOTICE("%s: %s waits for GPIO controller %s, the controller of its PHY reset line, before its driver can start",
               busName, consumer->Name, controller != NULL ? controller->Name : "?");
    } else if (log == DmWaitingLogTrace) {
        TRACE("%s: %s waits for GPIO controller %s, the controller of its PHY reset line, before its driver can start",
              busName, consumer->Name, controller != NULL ? controller->Name : "?");
    }
    return 1;
}
