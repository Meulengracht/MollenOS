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
 * Decides whether a device must wait for a dependency owner before it is
 * given to a driver, and keeps that state in the consumer record of the
 * device.
 *
 * A driver cannot finish DevicePrepare while a clock, supply or other
 * dependency has no owner. Handing it the device anyway only produces a failed
 * prepare and a driver that gives up. So the device is published but not
 * matched with a driver (DmConsumerWaitingMark). When an owner registers, the
 * platform bus and the RP1 bus walk their devices and pass each one to
 * DmConsumerWaitingRelease. It binds a device that misses nothing any more,
 * from a separate job. A device whose owner never appears stays published and
 * unassigned for the life of deviced.
 *
 * Most waiting devices have no driver at all, for example the audio codec on
 * the Raspberry Pi 4. Their detail is only traced, unless the caller asks
 * for a NOTICE line.
 *
 * A device of the ACPI device bus waits the same way, but for the controller
 * that a connection of its _CRS names (DmWaitingForController). The ACPI bus
 * holds the device back and releases it in bus/acpi/connections.c.
 */

#include <ddk/utils.h>
#include <devices.h>
#include <os/usched/job.h>
#include <os/usched/mutex.h>
#include <stdatomic.h>
#include <stdio.h>

#include <dependency/consumer/consumer.h>
#include <dependency/controller/record.h>
#include <dependency/owners.h>

static struct usched_mtx            g_waitingLock;
static struct DmWaitingBusListener* g_waitingListeners;
static atomic_uint                  g_waitingBusCount = 0;

void
DmWaitingInitialize(void)
{
    usched_mtx_init(&g_waitingLock, USCHED_MUTEX_PLAIN);
}

static void
__BindWaitingDevice(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    uuid_t  deviceId = (uuid_t)(uintptr_t)argument;
    oserr_t status;

    _CRT_UNUSED(cancellationToken);

    // Runs without any lock held. Binding takes the DMA and registry locks
    // and may start the driver.
    status = DmDeviceEnableDriverBinding(deviceId);
    if (status != OS_EOK) {
        WARNING("__BindWaitingDevice: device %u could not be bound (%u)", deviceId, status);
    }
}

void
DmWaitingRegisterBus(
    _InOut_ struct DmWaitingBusListener* listener,
    _In_    DmWaitingBusReleaseFn        release,
    _In_    void*                        context)
{
    struct DmWaitingBusListener* current;

    usched_mtx_lock(&g_waitingLock);
    for (current = g_waitingListeners; current != NULL; current = current->Next) {
        if (current == listener) {
            usched_mtx_unlock(&g_waitingLock);
            return;
        }
    }
    listener->Release = release;
    listener->Context = context;
    listener->Next = g_waitingListeners;
    g_waitingListeners = listener;
    atomic_fetch_add(&g_waitingBusCount, 1);
    usched_mtx_unlock(&g_waitingLock);
}

void
DmWaitingUnregisterBus(
    _InOut_ struct DmWaitingBusListener* listener)
{
    struct DmWaitingBusListener** link;

    usched_mtx_lock(&g_waitingLock);
    for (link = &g_waitingListeners; *link != NULL; link = &(*link)->Next) {
        if (*link == listener) {
            *link = listener->Next;
            listener->Next = NULL;
            atomic_fetch_sub(&g_waitingBusCount, 1);
            break;
        }
    }
    usched_mtx_unlock(&g_waitingLock);
}

static void
__NotifyWaitingBusesJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    struct DmWaitingBusListener* listener;

    _CRT_UNUSED(cancellationToken);

    usched_mtx_lock(&g_waitingLock);
    for (listener = g_waitingListeners; listener != NULL; listener = listener->Next) {
        if (listener->Context == argument) {
            continue;
        }
        listener->Release(listener->Context);
    }
    usched_mtx_unlock(&g_waitingLock);
}

void
DmWaitingNotifyOtherBuses(
    _In_ void* excludeContext)
{
    uuid_t job;

    if (atomic_load(&g_waitingBusCount) <= 1) {
        return;
    }

    job = usched_job_queue(__NotifyWaitingBusesJob, excludeContext);
    if (job == UUID_INVALID) {
        ERROR("DmWaitingNotifyOtherBuses: cross-bus release job could not be queued");
    }
}

static const char*
__BusName(
    _In_ const struct DmDependencyConsumer* consumer)
{
    return consumer->BusName != NULL ? consumer->BusName : "Platform";
}

static const char*
__KindName(
    _In_ enum FdtPlatformDependencyKind kind)
{
    switch (kind) {
        case FdtPlatformPower:  return "power domain";
        case FdtPlatformSupply: return "supply";
        case FdtPlatformClock:  return "clock";
        case FdtPlatformReset:  return "reset";
        case FdtPlatformPins:   return "pin state";
        case FdtPlatformGpio:   return "GPIO line";
        case FdtPlatformI2c:    return "I2C controller";
    }
    return "dependency";
}

static void
__WaitingLog(
    _In_ struct DmDependencyConsumer* consumer,
    _In_ uint32_t                     first,
    _In_ uint32_t                     missing,
    _In_ enum DmWaitingLog            log)
{
    const struct FdtPlatformDependency* dependency = &consumer->Plan[first];
    const struct FdtResources*          node = FdtTreeNode(consumer->Tree, dependency->NodeOffset);
    const struct FdtResources*          state;
    const char*                         busName = __BusName(consumer);
    char                                what[96];

    if (dependency->Kind == FdtPlatformPins) {
        // The argument of a pin entry is the state node, so name that node.
        state = FdtTreeNode(consumer->Tree, dependency->Arguments[0]);
        snprintf(what, sizeof(what), "pin state %s of %s",
                 state != NULL ? state->Name : "?", node != NULL ? node->Name : "?");
    } else if (dependency->ArgumentCount != 0) {
        snprintf(what, sizeof(what), "%s %s %u",
                 __KindName(dependency->Kind), node != NULL ? node->Name : "?", dependency->Arguments[0]);
    } else {
        snprintf(what, sizeof(what), "%s %s",
                 __KindName(dependency->Kind), node != NULL ? node->Name : "?");
    }

    // Most waiting devices have no driver at all, so their detail is only
    // traced. A device that a known driver matches is worth an operator's
    // attention, and the caller asks for that line at NOTICE level.
    if (log == DmWaitingLogNotice) {
        NOTICE("%s: %s waits for %s before its driver can start (%u of %u dependencies have no owner)",
               busName, consumer->Name, what, missing, consumer->PlanCount);
    } else {
        TRACE("%s: %s waits for %s before its driver can start (%u of %u dependencies have no owner)",
              busName, consumer->Name, what, missing, consumer->PlanCount);
    }
}

int
DmConsumerWaitingCheck(
    _In_ struct DmDependencyConsumer* consumer,
    _In_ enum DmWaitingLog            log)
{
    uint32_t missing = 0;
    uint32_t first = 0;

    // A device whose plan did not decode does not wait. It is given to its
    // driver, and DevicePrepare reports the decoding error. This check only
    // decides, so it logs nothing about the plan.
    if (consumer->PlanStatus != OS_EOK) {
        return 0;
    }

    for (uint32_t i = 0; i < consumer->PlanCount; i++) {
        if (consumer->Plan[i].Fixed) {
            continue;
        }
        if (DmDependencyFindOwner(&consumer->Plan[i]) != NULL) {
            continue;
        }
        if (missing == 0) {
            first = i;
        }
        missing++;
    }

    if (missing != 0 && log != DmWaitingLogNone) {
        __WaitingLog(consumer, first, missing, log);
    }
    return missing != 0;
}

int
DmConsumerWaitingMark(
    _InOut_ struct DmDependencyConsumer* consumer,
    _In_    struct usched_mtx*           busLock,
    _In_    enum DmWaitingLog            log)
{
    int waiting;

    // Decide and mark under the bus lock, so an owner that registers from now
    // on sees the mark and releases the device.
    usched_mtx_lock(busLock);

    // The check asks the owners, which the dependency lock protects.
    DmDependencyLock();
    waiting = DmConsumerWaitingCheck(consumer, log);
    DmDependencyUnlock();
    consumer->Binding = waiting ? DmConsumerBindingWaiting : DmConsumerBindingAllowed;
    usched_mtx_unlock(busLock);
    return waiting;
}

int
DmConsumerIsWaiting(
    _In_ const struct DmDependencyConsumer* consumer,
    _In_ struct usched_mtx*                 busLock)
{
    int waiting;

    usched_mtx_lock(busLock);
    waiting = consumer->Binding == DmConsumerBindingWaiting;
    usched_mtx_unlock(busLock);
    return waiting;
}

void
DmConsumerWaitingRelease(
    _InOut_ struct DmDependencyConsumer* consumer,
    _In_    uuid_t                       deviceId)
{
    uuid_t job;

    if (consumer->Binding != DmConsumerBindingWaiting || DmConsumerWaitingCheck(consumer, DmWaitingLogNone)) {
        return;
    }

    // A device that is still being published has no ID yet. Its publisher
    // sees the changed state (DmConsumerIsWaiting) and allows the binding
    // itself.
    if (deviceId == UUID_INVALID) {
        consumer->Binding = DmConsumerBindingAllowed;
        return;
    }

    // The job is the only thing that binds the device. Without it the device
    // keeps waiting, so the next release tries again. The job gets the device
    // ID, because the bus and its devices may be removed before it runs.
    job = usched_job_queue(__BindWaitingDevice, (void*)(uintptr_t)deviceId);
    if (job == UUID_INVALID) {
        ERROR("DmConsumerWaitingRelease: device %u binding job could not be queued, the device keeps waiting",
              deviceId);
        return;
    }

    NOTICE("%s: %s has every dependency owner, binding its driver", __BusName(consumer), consumer->Name);
    consumer->Binding = DmConsumerBindingAllowed;
}

int
DmWaitingForController(
    _In_ const char* path,
    _In_ uint32_t    kind)
{
    // An empty path never matches a record, as every ACPI device has one.
    struct DmController* controller = DmControllerFindAcpi(path, kind);

    return controller == NULL || controller->State != DmControllerWorking;
}
