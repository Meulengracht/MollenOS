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
 * GENI I2C controllers: start, stop and transfers. See geni-i2c.h for the
 * lock rule.
 *
 * Start of a controller, in this order, by the start job without the module
 * lock. None of the steps reads a register, so a controller costs nothing
 * until a client asks for a transfer:
 * 1. DevicePrepare. The ACPI bus has nothing to switch (D22), but deviced
 *    requires it before DeviceControllerEnable.
 * 2. Map the register range.
 * 3. Reserve the engine's interrupt with the bus. No handler yet.
 * 4. Take the bus speed: the driver evaluates CLKD of its device through
 *    deviced and takes its 400 kHz row (timing.c). This is the only
 *    evaluation, and it comes before any register read.
 * 5. DeviceControllerEnable(DEVICE_CONTROLLER_I2C), so deviced lets the
 *    devices that name this controller in _CRS go to their drivers.
 * There is no DeviceStart: the driver moves every byte through the FIFOs and
 * the engine never masters DMA (I11).
 *
 * The first transfer then logs one line that names the device and the
 * register base, reads the identity registers and logs what it found
 * (I12). An engine without I2C firmware or with its FIFO interface off is
 * refused for good. Otherwise the engine is set up, and a job of its own
 * turns on the interrupt through the bus.
 *
 * Teardown: stop the transfers and wait, a bounded time, for every job that
 * uses the controller, then turn the engine's events off. Then, without the
 * module lock, give the resources back in the opposite order of the start:
 * let deviced go of the controller kind, remove the interrupt and put back
 * the registers the driver changed, unmap, DeviceStop.
 */

#include <ddk/devices/controller.h>
#include <ddk/devices/resources.h>
#include <ddk/utils.h>
#include <errno.h>
#include <os/usched/job.h>
#include <os/usched/mutex.h>
#include <os/usched/usched.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "geni-i2c.h"
#include "registers.h"

// Time limit of one message: at least 300 ms, which leaves room for a device
// that stretches the clock, and ten times the time of its bytes on the wire
// (9 bits per byte with the acknowledge).
#define __MESSAGE_MINIMUM_US  300000U
#define __BITS_PER_BYTE       9U
#define __SAFETY_FACTOR       10U
#define __MICROSECONDS        1000000U

// How long a cancel and then an abort may take
#define __STOP_LIMIT_US 1000000U

// After a message ran out of time, how long the driver waits once more
// before it reads the engine's events, so an event whose handler has run but
// which the event loop has not handed over yet is not taken for a lost one.
#define __EVENT_GRACE_US 50000U

// How long a transfer waits for the bus to answer the interrupt setup of the
// first transfer.
#define __CONNECT_LIMIT_US 2000000U

// How long a transfer waits for another transfer to free the bus. How many
// may wait at once is in geni-i2c.h (GENI_WAITING_LIMIT). A transfer that
// holds the bus ends within its limits (the interrupt setup, its messages, a
// cancel and an abort), so the longest answer is this wait plus the longest
// transfer. See contracts/i2c.gr.
#define __BUS_WAIT_LIMIT_US 4000000U

// How long the teardown and the protocol answer wait for the jobs that use a
// controller. Transfers end within about 5 s. The start and the interrupt
// setup wait for deviced without a limit of their own.
#define __TEARDOWN_LIMIT_US 6000000U
#define __READY_LIMIT_US    5000000U

static list_t            g_controllers = LIST_INIT;
static struct usched_mtx g_lock;
static uint32_t          g_teardownPass;

// g_lock must be held.
static GeniController_t*
__FindController(
    _In_ uuid_t deviceId)
{
    return list_find_value(&g_controllers, (void*)(uintptr_t)deviceId);
}

// Tells whether a line of the controller is due: true the first time only.
// g_lock must be held.
static bool
__FirstTime(
    _InOut_ GeniController_t* controller,
    _In_    uint32_t          line)
{
    if (controller->Logged & line) {
        return false;
    }
    controller->Logged |= line;
    return true;
}

static const char*
__ResultName(
    _In_ enum GeniMessageResult result)
{
    switch (result) {
        case GENI_RESULT_SUCCESS: return "done";
        case GENI_RESULT_ADDRESS_NACK: return "no answer to the address (NACK)";
        case GENI_RESULT_DATA_NACK: return "a written byte was refused (NACK)";
        case GENI_RESULT_TIMEOUT: return "timed out, the command was stopped";
        case GENI_RESULT_BUS_ERROR: return "bus error";
        case GENI_RESULT_ARBITRATION_LOST: return "arbitration lost";
        default: return "unknown";
    }
}

// Sets a deadline a number of microseconds from now. A clock that can't be
// read is logged once per controller. g_lock must be held.
static oserr_t
__Deadline(
    _InOut_ GeniController_t* controller,
    _In_    uint64_t          microseconds,
    _Out_   struct timespec*  deadline)
{
    if (usched_deadline_after_us(microseconds, deadline) == 0) {
        return OS_EOK;
    }

    if (__FirstTime(controller, GENI_LOGGED_CLOCK)) {
        ERROR("geni-i2c: %s: reading the monotonic clock failed (%i), later failures are not logged",
              controller->Path, errno);
    }
    return OS_EUNKNOWN;
}

// Waits on the controller's condition until the deadline. g_lock must be
// held. Returns OS_ETIMEOUT once the deadline has passed.
static oserr_t
__Wait(
    _InOut_ GeniController_t*      controller,
    _In_    const struct timespec* deadline)
{
    if (usched_cnd_timedwait(&controller->Changed, &g_lock, deadline) == 0) {
        return OS_EOK;
    }

    if (errno != ETIME && __FirstTime(controller, GENI_LOGGED_WAIT)) {
        ERROR("geni-i2c: %s: waiting for the engine failed (%i), later failures are not logged",
              controller->Path, errno);
    }
    return OS_ETIMEOUT;
}

// Ends an activity and wakes those who wait for it. g_lock must be held.
static void
__EndActivity(
    _InOut_ GeniController_t* controller)
{
    controller->Activities--;
    usched_cnd_notify_all(&controller->Changed);
}

/******************************************************************************
 * Start, by the start job without g_lock.
 *****************************************************************************/

// Start steps 1 and 2.
static oserr_t
__MapController(
    _InOut_ GeniController_t* controller)
{
    struct DeviceResources resources;
    DeviceIo_t*            range;
    oserr_t                status;

    status = DeviceSetStage(controller->DeviceId, DevicePrepare);
    if (status != OS_EOK) {
        ERROR("geni-i2c: %s: start failed, preparing the device: %u", controller->Path, status);
        controller->Resources = GENI_RESOURCES_PREPARE_FAILED;
        return status;
    }
    controller->Resources = GENI_RESOURCES_PREPARED;

    status = DeviceGetResources(controller->DeviceId, &resources);
    if (status != OS_EOK) {
        ERROR("geni-i2c: %s: start failed, reading the device resources: %u", controller->Path, status);
        return status;
    }

    // An engine has one 16 KiB register range. The driver only uses its
    // first GENI_REGISTERS_END bytes.
    range = &resources.Registers[0];
    if (resources.Count < 1 || range->Type != DeviceIoMemoryBased ||
        range->Access.Memory.Length < GENI_REGISTERS_END) {
        ERROR("geni-i2c: %s: start failed, the device needs a memory register range of at least 0x%x bytes "
              "(%u ranges, type %u, length 0x%zx)", controller->Path, GENI_REGISTERS_END,
              resources.Count, resources.Count > 0 ? range->Type : 0,
              resources.Count > 0 ? range->Access.Memory.Length : 0);
        return OS_ENOTSUPPORTED;
    }

    controller->Registers = *range;
    status = DeviceIoAcquire(&controller->Registers);
    if (status != OS_EOK) {
        ERROR("geni-i2c: %s: start failed, mapping the register range: %u", controller->Path, status);
        return status;
    }
    controller->Resources = GENI_RESOURCES_MAPPED;
    controller->Engine.Registers = &controller->Registers;
    controller->Engine.Name = controller->Path;
    return OS_EOK;
}

// Start steps 3 to 5 on a mapped controller.
static oserr_t
__EnableController(
    _InOut_ GeniController_t* controller)
{
    oserr_t status;

    // A reservation that fails half way is undone by the teardown, so the
    // step counts from before the call. GeniInterruptReserve logs its own
    // failure.
    controller->Resources = GENI_RESOURCES_INTERRUPT;
    status = GeniInterruptReserve(&controller->Interrupt, controller->DeviceId);
    if (status != OS_EOK) {
        return status;
    }

    usched_mtx_lock(&g_lock);
    controller->EventDescriptor = controller->Interrupt.EventDescriptor;
    usched_mtx_unlock(&g_lock);

    status = GeniTimingQuery(controller->DeviceId, controller->Path, &controller->Timing);
    if (status != OS_EOK) {
        ERROR("geni-i2c: %s: start failed, reading the bus speed: %u", controller->Path, status);
        return status;
    }

    if (!GeniTimingValid(&controller->Timing)) {
        ERROR("geni-i2c: %s: start failed, the bus timing does not fit the engine (divider %u, high %u, "
              "low %u, cycle %u)", controller->Path, controller->Timing.ClockDivider,
              controller->Timing.HighCount, controller->Timing.LowCount, controller->Timing.CycleCount);
        return OS_ENOTSUPPORTED;
    }

    status = DeviceControllerEnable(controller->DeviceId, DEVICE_CONTROLLER_I2C);
    if (status != OS_EOK) {
        ERROR("geni-i2c: %s: start failed, deviced did not accept the I2C controller: %u",
              controller->Path, status);
        return status;
    }
    controller->Resources = GENI_RESOURCES_CONTROLLER_KIND;
    return OS_EOK;
}

/******************************************************************************
 * Teardown steps, by the teardown job without g_lock. Each gives back one
 * resource and logs its own failure.
 *****************************************************************************/

// Tells whether GeniEngineSetup ran on the engine, so its saved registers
// hold what firmware left. An engine is only connecting, ready or faulted
// after setup ran.
static bool
__EngineWasSetUp(
    _In_ const GeniController_t* controller)
{
    return controller->EngineState == GENI_ENGINE_READY || controller->EngineState == GENI_ENGINE_FAULTED ||
           controller->EngineState == GENI_ENGINE_CONNECTING;
}

static oserr_t
__ReleaseControllerKind(
    _InOut_ GeniController_t* controller)
{
    oserr_t status;

    status = DeviceControllerDisable(controller->DeviceId, DEVICE_CONTROLLER_I2C);
    if (status != OS_EOK) {
        ERROR("geni-i2c: %s: teardown stopped, deviced did not let the I2C controller go: %u",
              controller->Path, status);
    }
    return status;
}

// Removes the interrupt, then puts back the registers the driver changed. A
// refused or untouched engine had none changed.
static oserr_t
__ReleaseInterrupt(
    _InOut_ GeniController_t* controller)
{
    oserr_t status;

    status = GeniInterruptRelease(&controller->Interrupt, controller->DeviceId);
    if (status != OS_EOK) {
        return status;
    }

    // The descriptor is closed, and a new controller may get its number. A
    // controller that a later step keeps listed must not take its events.
    usched_mtx_lock(&g_lock);
    controller->EventDescriptor = -1;
    usched_mtx_unlock(&g_lock);

    if (__EngineWasSetUp(controller)) {
        status = GeniEngineRestore(&controller->Engine);
        if (status != OS_EOK) {
            // The engine keeps the driver's configuration, with every event
            // off. Teardown goes on.
            WARNING("geni-i2c: %s: putting the engine's registers back failed: %u", controller->Path, status);
        }
    }
    return OS_EOK;
}

static oserr_t
__ReleaseRegisters(
    _InOut_ GeniController_t* controller)
{
    oserr_t status;

    status = DeviceIoRelease(&controller->Registers);
    if (status != OS_EOK) {
        ERROR("geni-i2c: %s: teardown stopped, unmapping the register range failed: %u", controller->Path, status);
    }
    return status;
}

static oserr_t
__StopDevice(
    _InOut_ GeniController_t* controller)
{
    oserr_t status;

    status = DeviceSetStage(controller->DeviceId, DeviceStop);
    if (status != OS_EOK) {
        ERROR("geni-i2c: %s: teardown stopped, stopping the device failed: %u", controller->Path, status);
    }
    return status;
}

// After a failed prepare the driver itself holds nothing, so a failed stop
// is only logged and the teardown goes on.
static oserr_t
__StopDeviceAfterFailedPrepare(
    _InOut_ GeniController_t* controller)
{
    oserr_t status;

    status = DeviceSetStage(controller->DeviceId, DeviceStop);
    if (status != OS_EOK) {
        WARNING("geni-i2c: %s: stopping the device after its failed prepare failed: %u", controller->Path, status);
    }
    return OS_EOK;
}

// Gives the resources back one step at a time, in the opposite order of the
// start. A step that fails keeps Resources at that step.
static oserr_t
__ReleaseResources(
    _InOut_ GeniController_t* controller)
{
    enum GeniResourceStep next;
    oserr_t               status;

    while (controller->Resources != GENI_RESOURCES_NONE) {
        switch (controller->Resources) {
            case GENI_RESOURCES_CONTROLLER_KIND:
                status = __ReleaseControllerKind(controller);
                next = GENI_RESOURCES_INTERRUPT;
                break;
            case GENI_RESOURCES_INTERRUPT:
                status = __ReleaseInterrupt(controller);
                next = GENI_RESOURCES_MAPPED;
                break;
            case GENI_RESOURCES_MAPPED:
                status = __ReleaseRegisters(controller);
                next = GENI_RESOURCES_PREPARED;
                break;
            case GENI_RESOURCES_PREPARED:
                status = __StopDevice(controller);
                next = GENI_RESOURCES_NONE;
                break;
            case GENI_RESOURCES_PREPARE_FAILED:
                status = __StopDeviceAfterFailedPrepare(controller);
                next = GENI_RESOURCES_NONE;
                break;
            default:
                ERROR("geni-i2c: %s: teardown stopped at an unknown step %u", controller->Path,
                      controller->Resources);
                return OS_EINVALPARAMS;
        }

        if (status != OS_EOK) {
            return status;
        }
        controller->Resources = next;
    }
    return OS_EOK;
}

/******************************************************************************
 * Teardown, with g_lock held.
 *****************************************************************************/

// Names the job a teardown waits for, for its line. g_lock must be held.
static const char*
__ActivityName(
    _In_ const GeniController_t* controller)
{
    if (controller->EngineState == GENI_ENGINE_CONNECTING) {
        return "the interrupt setup through the bus";
    }
    if (controller->Resources != GENI_RESOURCES_CONTROLLER_KIND) {
        return "the start of the controller";
    }
    return "a transfer";
}

// Stops the transfers and waits for every job that uses the controller, at
// most __TEARDOWN_LIMIT_US. A running transfer sees the state, stops its
// command and leaves. A transfer that waits for the interrupt setup leaves
// at once. Then the engine's events go off. g_lock must be held.
static oserr_t
__StopActivities(
    _InOut_ GeniController_t* controller)
{
    struct timespec deadline;
    oserr_t         status;

    controller->State = GENI_CONTROLLER_STOPPING;
    usched_cnd_notify_all(&controller->Changed);

    status = __Deadline(controller, __TEARDOWN_LIMIT_US, &deadline);
    if (status != OS_EOK) {
        return status;
    }

    while (controller->Activities != 0) {
        if (__Wait(controller, &deadline) == OS_ETIMEOUT && controller->Activities != 0) {
            // The job may still write the record, so it is kept as it is. A
            // later teardown waits again.
            ERROR("geni-i2c: %s: teardown waited %u ms for %s, the controller is kept with its resources",
                  controller->Path, __TEARDOWN_LIMIT_US / 1000U, __ActivityName(controller));
            return OS_ETIMEOUT;
        }
    }

    // The events go off before the interrupt goes, so the line is low when
    // the handler is removed. A register write can only fail for a bad
    // argument. If it did, the line could stay high, but removing the
    // interrupt turns its delivery off first (DeviceInterruptDestroy waits
    // for the handler and unbinds it), so a high line raises nothing more.
    if (__EngineWasSetUp(controller)) {
        status = GeniEngineQuiet(&controller->Engine);
        if (status != OS_EOK) {
            WARNING("geni-i2c: %s: turning the engine's events off failed, removing its interrupt anyway: %u",
                    controller->Path, status);
        }
    }
    controller->State = GENI_CONTROLLER_RELEASING;
    return OS_EOK;
}

// Tears the controller down and frees it. On failure it stays listed and
// keeps what it holds, and a later call goes on from where it stopped.
// g_lock must be held, and is let go while deviced is asked.
static oserr_t
__TeardownController(
    _InOut_ GeniController_t* controller)
{
    oserr_t status;

    if (controller->Teardown == GENI_TEARDOWN_RUNNING) {
        return OS_EBUSY;
    }
    controller->Teardown = GENI_TEARDOWN_RUNNING;

    if (controller->State != GENI_CONTROLLER_RELEASING) {
        status = __StopActivities(controller);
        if (status != OS_EOK) {
            controller->Teardown = GENI_TEARDOWN_NONE;
            return status;
        }
    }

    // From here only this job uses the controller. Its events are taken
    // as ours and left alone (GeniControllersHandleEvent).
    usched_mtx_unlock(&g_lock);
    status = __ReleaseResources(controller);
    usched_mtx_lock(&g_lock);
    if (status != OS_EOK) {
        controller->Teardown = GENI_TEARDOWN_NONE;
        return status;
    }

    list_remove(&g_controllers, &controller->Header);
    TRACE("geni-i2c: %s: released", controller->Path);
    free(controller);
    return OS_EOK;
}

/******************************************************************************
 * Transfers, with g_lock held.
 *****************************************************************************/

// Waits for the stop of the running command after a cancel or an abort.
static oserr_t
__WaitStopped(
    _InOut_ GeniController_t* controller,
    _In_    GeniMessage_t*    message)
{
    struct timespec deadline;
    oserr_t         status;

    status = __Deadline(controller, __STOP_LIMIT_US, &deadline);
    if (status != OS_EOK) {
        return status;
    }

    while (message->State != GENI_MESSAGE_STOPPED) {
        if (__Wait(controller, &deadline) == OS_ETIMEOUT) {
            return message->State == GENI_MESSAGE_STOPPED ? OS_EOK : OS_ETIMEOUT;
        }
    }
    return OS_EOK;
}

// Stops the running command, first with a cancel and then, if the cancel
// does not finish in time, with an abort.
// If the engine fails both requests it will be marked FAULTED.
static oserr_t
__StopMessage(
    _InOut_ GeniController_t* controller,
    _In_    GeniMessage_t*    message)
{
    oserr_t status;

    status = GeniEngineCancel(&controller->Engine);
    if (status == OS_EOK) {
        status = __WaitStopped(controller, message);
        if (status == OS_EOK) {
            return OS_EOK;
        }
    }

    TRACE("geni-i2c: %s: the cancel did not finish (%u), aborting", controller->Path, status);
    status = GeniEngineAbort(&controller->Engine);
    if (status == OS_EOK) {
        status = __WaitStopped(controller, message);
        if (status == OS_EOK) {
            return OS_EOK;
        }
    }

    ERROR("geni-i2c: %s: the engine did not stop its command after a cancel and an abort (%u), "
          "its transfers are refused from now on", controller->Path, status);
    controller->EngineState = GENI_ENGINE_FAULTED;
    return OS_EDEVFAULT;
}

// Whether a message needs its command stopped. A command that still
// runs (a timeout, or a stop of the controller), and one that ended with an
// error, except a NACK on the address, after which the engine is idle. This
// is the rule of Linux's geni_i2c_rx_one_msg and geni_i2c_tx_one_msg. A
// message whose command was never written has nothing to stop.
static bool
__CommandNeedsStop(
    _In_ const GeniMessage_t* message)
{
    if (message->State == GENI_MESSAGE_IDLE) {
        return false;
    }
    if (message->State == GENI_MESSAGE_RUNNING) {
        return true;
    }
    return message->Result != GENI_RESULT_SUCCESS && message->Result != GENI_RESULT_ADDRESS_NACK;
}

// After a message ran out of time: events that are on and pending in the
// engine mean the line raised no interrupt that reached the driver. The
// driver first waits a little longer, as the fast handler may have taken an
// event the event loop has not handed over yet (the handler turns every
// event off, so such an event no longer shows as on and pending). Logged once
// per controller, with the values, as the screen of a machine without a
// serial port has nothing else to show.
static void
__CheckMissedInterrupt(
    _InOut_ GeniController_t* controller,
    _In_    GeniMessage_t*    message)
{
    struct timespec grace;
    uint32_t        status;
    uint32_t        enabled;

    if (__Deadline(controller, __EVENT_GRACE_US, &grace) != OS_EOK) {
        return;
    }
    while (message->State == GENI_MESSAGE_RUNNING && __Wait(controller, &grace) == OS_EOK) { }
    if (message->State != GENI_MESSAGE_RUNNING) {
        return;
    }

    GeniEngineReadEvents(&controller->Engine, &status, &enabled);
    if ((status & enabled) != 0 && __FirstTime(controller, GENI_LOGGED_MISSED_INTERRUPT)) {
        ERROR("geni-i2c: %s: no interrupt arrived in %u ms although events wait (M_IRQ_STATUS 0x%x, "
              "M_IRQ_EN 0x%x)", controller->Path, __EVENT_GRACE_US / 1000U, status, enabled);
    }
}

// Waits for the end of a running message. Returns OS_EOK when it ended,
// OS_ETIMEOUT at its deadline, OS_ECANCELLED when the controller stops.
static oserr_t
__WaitMessage(
    _InOut_ GeniController_t*      controller,
    _In_    GeniMessage_t*         message,
    _In_    const struct timespec* deadline)
{
    while (message->State == GENI_MESSAGE_RUNNING) {
        if (controller->State != GENI_CONTROLLER_READY) {
            return OS_ECANCELLED;
        }
        if (__Wait(controller, deadline) == OS_ETIMEOUT && message->State == GENI_MESSAGE_RUNNING) {
            return OS_ETIMEOUT;
        }
    }
    return OS_EOK;
}

// Runs one message on the bus and waits for its end.
static oserr_t
__RunMessage(
    _InOut_ GeniController_t* controller,
    _InOut_ GeniMessage_t*    message,
    _In_    uint32_t          address,
    _In_    enum GeniBusEnd   end)
{
    struct timespec deadline;
    uint64_t        limitUs;
    oserr_t         startStatus;
    oserr_t         waitStatus = OS_EOK;
    oserr_t         stopStatus = OS_EOK;
    oserr_t         endStatus;

    limitUs = ((uint64_t)message->Length * __BITS_PER_BYTE * __SAFETY_FACTOR * __MICROSECONDS) /
              controller->Timing.BusHz;
    if (limitUs < __MESSAGE_MINIMUM_US) {
        limitUs = __MESSAGE_MINIMUM_US;
    }

    startStatus = __Deadline(controller, limitUs, &deadline);
    if (startStatus != OS_EOK) {
        return startStatus;
    }

    startStatus = GeniEngineStart(&controller->Engine, message, address, end);
    if (startStatus != OS_EOK) {
        if (__FirstTime(controller, GENI_LOGGED_COMMAND_START)) {
            ERROR("geni-i2c: %s: starting a command failed (%u), later failures are not logged",
                  controller->Path, startStatus);
        }
        // A command that may run is stopped below like a timed out one.
        message->Result = GENI_RESULT_BUS_ERROR;
    } else {
        waitStatus = __WaitMessage(controller, message, &deadline);
        if (waitStatus == OS_ETIMEOUT) {
            __CheckMissedInterrupt(controller, message);
            if (message->State == GENI_MESSAGE_RUNNING && message->Result == GENI_RESULT_SUCCESS) {
                message->Result = GENI_RESULT_TIMEOUT;
            }
        }
    }

    if (__CommandNeedsStop(message)) {
        stopStatus = __StopMessage(controller, message);
    }

    endStatus = GeniEngineEnd(&controller->Engine);
    if (endStatus != OS_EOK && __FirstTime(controller, GENI_LOGGED_COMMAND_END)) {
        ERROR("geni-i2c: %s: turning the events off after a command failed (%u), later failures are not logged",
              controller->Path, endStatus);
    }

    // The first error that tells the client most: an engine that did not
    // stop, the start of the command, a stop of the controller.
    if (stopStatus == OS_EDEVFAULT) {
        return stopStatus;
    }
    if (startStatus != OS_EOK) {
        return startStatus;
    }
    if (waitStatus == OS_ECANCELLED) {
        return OS_ECANCELLED;
    }
    return stopStatus;
}

// Turns on the engine's interrupt through the bus, as its own job. The bus
// answers through deviced, and that answer reaches the module through its
// event loop. No job may hold g_lock while it waits for such an answer: the
// event loop takes g_lock for every interrupt event, and would then never
// read the answer. So this job runs without g_lock, and the transfer that
// started it waits for it with a time limit. The job is an activity of the
// controller, so teardown waits for it.
static void
__ConnectInterrupt(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    GeniController_t* controller = argument;
    oserr_t           status;

    (void)cancellationToken;
    status = GeniInterruptEnable(&controller->Interrupt, controller->DeviceId, &controller->Registers);

    usched_mtx_lock(&g_lock);
    if (status != OS_EOK) {
        ERROR("geni-i2c: %s: turning on the interrupt through the bus failed (%u), its transfers are refused",
              controller->Path, status);
        controller->EngineState = GENI_ENGINE_FAULTED;
    } else {
        if (controller->Logged & GENI_LOGGED_SLOW_SETUP) {
            DEBUG("geni-i2c: %s: the interrupt setup finished late, transfers go on", controller->Path);
        }
        controller->EngineState = GENI_ENGINE_READY;
    }
    __EndActivity(controller);
    usched_mtx_unlock(&g_lock);
}

// Waits for __ConnectInterrupt, at most __CONNECT_LIMIT_US, or until the
// controller stops. The first wait that runs out logs one line, which names
// the step.
static oserr_t
__WaitConnected(
    _InOut_ GeniController_t* controller)
{
    struct timespec deadline;
    oserr_t         status;

    status = __Deadline(controller, __CONNECT_LIMIT_US, &deadline);
    if (status != OS_EOK) {
        return status;
    }

    while (controller->EngineState == GENI_ENGINE_CONNECTING) {
        if (controller->State != GENI_CONTROLLER_READY) {
            return OS_ECANCELLED;
        }
        if (__Wait(controller, &deadline) == OS_ETIMEOUT &&
            controller->EngineState == GENI_ENGINE_CONNECTING) {
            if (__FirstTime(controller, GENI_LOGGED_SLOW_SETUP)) {
                ERROR("geni-i2c: %s: the bus did not answer the interrupt setup within %u ms, transfers wait for it",
                      controller->Path, __CONNECT_LIMIT_US / 1000U);
            }
            return OS_ETIMEOUT;
        }
    }
    return controller->EngineState == GENI_ENGINE_READY ? OS_EOK : OS_EDEVFAULT;
}

// Reads the identity and decides whether the engine is usable. The line
// before the first read names the block. Returns OS_EOK for a usable engine.
static oserr_t
__ReadIdentity(
    _InOut_ GeniController_t* controller,
    _Out_   GeniIdentity_t*   identity)
{
    // A read of an engine without its clock can stop the whole machine, with
    // nothing more on the screen. This line is then the last one, and it
    // names the block.
    DEBUG("geni-i2c: %s registers at 0x%llx, reading them now", controller->Path,
          (unsigned long long)controller->Registers.Access.Memory.PhysicalBase);
    GeniEngineReadIdentity(&controller->Registers, identity);

    switch (GeniEngineCheckIdentity(identity)) {
        case GENI_IDENTITY_NOT_I2C:
            ERROR("geni-i2c: %s runs protocol %u, not I2C (3) (GENI_FW_REVISION_RO 0x%x), its transfers are refused",
                  controller->Path, identity->Protocol, identity->FirmwareRevision);
            return OS_ENOTSUPPORTED;
        case GENI_IDENTITY_FIFO_OFF:
            ERROR("geni-i2c: %s has its FIFO interface off (GENI_IF_DISABLE_RO 0x%x), its transfers are refused, "
                  "the driver has no DMA", controller->Path, identity->InterfaceDisable);
            return OS_ENOTSUPPORTED;
        case GENI_IDENTITY_FIFO_UNUSABLE:
            ERROR("geni-i2c: %s has FIFOs the driver can't use (SE_HW_PARAM_0 0x%x, SE_HW_PARAM_1 0x%x), "
                  "its transfers are refused", controller->Path, identity->HardwareParameters0,
                  identity->HardwareParameters1);
            return OS_ENOTSUPPORTED;
        default:
            break;
    }

    DEBUG("geni-i2c: %s I2C firmware 0x%x, FIFO on, TX FIFO %u words, RX FIFO %u words, %u kHz from %s",
          controller->Path, identity->FirmwareRevision & GENI_FW_VERSION_MASK, identity->TxDepth,
          identity->RxDepth, controller->Timing.BusHz / 1000U,
          controller->Timing.Source == GENI_TIMING_CLKD ? "CLKD" : "System's table");
    return OS_EOK;
}

// Brings the engine up at the first transfer: reads its identity, sets it up
// and starts the job that turns on its interrupt, then waits for that job.
// Later transfers only wait for the job, or see the engine's state. The
// caller holds the bus.
static oserr_t
__BringUpEngine(
    _InOut_ GeniController_t* controller)
{
    GeniIdentity_t identity;
    oserr_t        status;

    switch (controller->EngineState) {
        case GENI_ENGINE_READY: return OS_EOK;
        case GENI_ENGINE_CONNECTING: return __WaitConnected(controller);
        case GENI_ENGINE_REFUSED: return OS_ENOTSUPPORTED;
        case GENI_ENGINE_FAULTED: return OS_EDEVFAULT;
        default: break;
    }

    status = __ReadIdentity(controller, &identity);
    if (status != OS_EOK) {
        controller->EngineState = GENI_ENGINE_REFUSED;
        return status;
    }

    controller->Engine.TxDepth = identity.TxDepth;
    controller->Engine.RxDepth = identity.RxDepth;
    status = GeniEngineSetup(&controller->Engine, &controller->Timing);
    if (status != OS_EOK) {
        ERROR("geni-i2c: %s: setting the engine up failed (%u), its transfers are refused",
              controller->Path, status);
        controller->EngineState = GENI_ENGINE_FAULTED;
        return OS_EDEVFAULT;
    }

    // The engine's events are off and cleared, so the line is low when
    // delivery starts.
    controller->EngineState = GENI_ENGINE_CONNECTING;
    controller->Activities++;
    if (usched_job_queue(__ConnectInterrupt, controller) == UUID_INVALID) {
        ERROR("geni-i2c: %s: starting the interrupt setup failed, its transfers are refused", controller->Path);
        controller->EngineState = GENI_ENGINE_FAULTED;
        __EndActivity(controller);
        return OS_EDEVFAULT;
    }
    return __WaitConnected(controller);
}

// Sets the counts of a message into the transfer. Bytes in the transmit FIFO
// are not on the bus yet, so only two write counts are known: all of them
// after success, and what the engine reports after a NACK on data. A read
// counts the bytes that came out of the receive FIFO.
static void
__CountMessage(
    _InOut_ GeniTransfer_t*      transfer,
    _In_    const GeniMessage_t* message)
{
    if (message->Kind == GENI_MESSAGE_READ) {
        transfer->Read = message->Moved;
        return;
    }

    transfer->Written = 0;
    if (message->Result == GENI_RESULT_SUCCESS && message->State == GENI_MESSAGE_FINISHED) {
        transfer->Written = message->Moved;
    } else if (message->Result == GENI_RESULT_DATA_NACK) {
        transfer->Written = message->BusLength < message->Length ? message->BusLength : message->Length;
    }
}

// Runs the messages of a transfer in order. The read follows the write with
// a repeated START, as the write keeps the bus. A failed message ends the
// transfer. A stop of the controller that comes after the write still starts
// the read: the write ended without a STOP, and only a command ends the
// transaction on the bus. __WaitMessage sees the stop at once, and the cancel
// of the read sends the STOP. The caller holds the bus.
static oserr_t
__RunTransfer(
    _InOut_ GeniController_t* controller,
    _InOut_ GeniTransfer_t*   transfer)
{
    GeniMessage_t messages[2];
    uint32_t      count = 0;
    uint32_t      i;
    oserr_t       status = OS_EOK;

    memset(messages, 0, sizeof(messages));
    if (transfer->WriteLength != 0) {
        messages[count].Kind = GENI_MESSAGE_WRITE;
        messages[count].Source = transfer->WriteData;
        messages[count++].Length = transfer->WriteLength;
    }

    if (transfer->ReadLength != 0) {
        messages[count].Kind = GENI_MESSAGE_READ;
        messages[count].Target = transfer->ReadData;
        messages[count++].Length = transfer->ReadLength;
    }

    for (i = 0; i < count; i++) {
        status = __RunMessage(controller, &messages[i], transfer->Address,
                              i + 1 < count ? GENI_BUS_KEEP : GENI_BUS_STOP);
        __CountMessage(transfer, &messages[i]);
        transfer->Result = messages[i].Result;
        if (status != OS_EOK || messages[i].Result != GENI_RESULT_SUCCESS) {
            break;
        }
    }

    if (status == OS_EOK && transfer->Result != GENI_RESULT_SUCCESS &&
        __FirstTime(controller, GENI_LOGGED_FAILED_TRANSFER)) {
        DEBUG("geni-i2c: %s address 0x%x: %s (the first failed transfer, later ones are not logged)",
              controller->Path, transfer->Address, __ResultName(transfer->Result));
    }
    return status;
}

// Counts the transfers of one caller that wait for the bus. g_lock must be
// held.
static uint32_t
__CountWaiting(
    _In_ const GeniController_t* controller,
    _In_ uint64_t                caller)
{
    uint32_t count = 0;
    uint32_t i;

    for (i = 0; i < controller->Waiting; i++) {
        if (controller->WaitingCallers[i] == caller) {
            count++;
        }
    }
    return count;
}

// Removes one waiting transfer of a caller. The entries of one caller are
// alike, so the first one found goes, and the last entry takes its place.
// Each waiting transfer adds one entry for its caller before it waits and
// removes one when it stops waiting, so an entry of the caller is always
// there. g_lock must be held.
static void
__StopWaiting(
    _InOut_ GeniController_t* controller,
    _In_    uint64_t          caller)
{
    uint32_t i;

    for (i = 0; i < controller->Waiting; i++) {
        if (controller->WaitingCallers[i] == caller) {
            controller->Waiting--;
            controller->WaitingCallers[i] = controller->WaitingCallers[controller->Waiting];
            return;
        }
    }
}

// Waits for the bus, at most __BUS_WAIT_LIMIT_US. While it waits, the
// transfer is one of the controller's waiting transfers, under its caller.
// Returns OS_EOK with the bus taken, OS_EBUSY after the limit, OS_ECANCELLED
// when the controller stops.
static oserr_t
__TakeBus(
    _InOut_ GeniController_t* controller,
    _In_    uint64_t          caller)
{
    struct timespec deadline;
    oserr_t         status;

    status = __Deadline(controller, __BUS_WAIT_LIMIT_US, &deadline);
    if (status != OS_EOK) {
        return status;
    }

    // Every way out of the wait passes __StopWaiting below: the bus is
    // free, the limit ran out, or the controller stops.
    controller->WaitingCallers[controller->Waiting++] = caller;
    while (controller->Bus == GENI_BUS_BUSY && controller->State == GENI_CONTROLLER_READY) {
        if (__Wait(controller, &deadline) == OS_ETIMEOUT && controller->Bus == GENI_BUS_BUSY) {
            status = OS_EBUSY;
            break;
        }
    }
    __StopWaiting(controller, caller);

    if (status == OS_EOK && controller->State != GENI_CONTROLLER_READY) {
        status = OS_ECANCELLED;
    }
    if (status == OS_EOK) {
        controller->Bus = GENI_BUS_BUSY;
    }
    return status;
}

oserr_t
GeniControllerTransfer(
    _In_    uuid_t          deviceId,
    _InOut_ GeniTransfer_t* transfer)
{
    GeniController_t* controller;
    oserr_t           status;

    transfer->Result = GENI_RESULT_SUCCESS;
    transfer->Written = 0;
    transfer->Read = 0;

    usched_mtx_lock(&g_lock);
    controller = __FindController(deviceId);
    if (controller == NULL || controller->State != GENI_CONTROLLER_READY) {
        usched_mtx_unlock(&g_lock);
        return OS_ENOENT;
    }

    // Each waiting call holds a receive buffer of the module's IPC server,
    // so the queue of one controller is kept short. One caller may take
    // only part of it, so other clients of the bus still get a place.
    if (controller->Waiting >= GENI_WAITING_LIMIT ||
        __CountWaiting(controller, transfer->Caller) >= GENI_WAITING_PER_CALLER) {
        usched_mtx_unlock(&g_lock);
        return OS_EBUSY;
    }

    controller->Activities++;
    status = __TakeBus(controller, transfer->Caller);
    if (status == OS_EOK) {
        status = __BringUpEngine(controller);
        if (status == OS_EOK) {
            status = __RunTransfer(controller, transfer);
        }
        controller->Bus = GENI_BUS_FREE;
    }

    TRACE("geni-i2c: %s address 0x%x: wrote %u of %u, read %u of %u, %s (%u)", controller->Path,
          transfer->Address, transfer->Written, transfer->WriteLength, transfer->Read,
          transfer->ReadLength, __ResultName(transfer->Result), status);
    __EndActivity(controller);
    usched_mtx_unlock(&g_lock);
    return status;
}

/******************************************************************************
 * The module's calls.
 *****************************************************************************/

void
GeniControllersInitialize(void)
{
    usched_mtx_init(&g_lock, USCHED_MUTEX_PLAIN);
}

void
GeniControllerRegister(
    _In_ uuid_t      deviceId,
    _In_ const char* path)
{
    GeniController_t* controller;
    oserr_t           status;

    controller = calloc(1, sizeof(GeniController_t));
    if (controller == NULL) {
        ERROR("geni-i2c: %s: start failed, allocating the controller", path);
        return;
    }

    ELEMENT_INIT(&controller->Header, (void*)(uintptr_t)deviceId, controller);
    controller->DeviceId = deviceId;
    controller->State = GENI_CONTROLLER_STARTING;
    controller->EventDescriptor = -1;
    strncpy(controller->Path, path, sizeof(controller->Path) - 1);
    usched_cnd_init(&controller->Changed);

    // The start is an activity, so a teardown that comes now waits for it.
    usched_mtx_lock(&g_lock);
    if (__FindController(deviceId) != NULL) {
        WARNING("geni-i2c: %s: device %u is already registered", path, deviceId);
        usched_mtx_unlock(&g_lock);
        free(controller);
        return;
    }
    controller->Activities = 1;
    list_append(&g_controllers, &controller->Header);
    usched_mtx_unlock(&g_lock);

    // The start asks deviced, so it runs without g_lock. Start lines: none.
    // deviced already logs which driver the device went to, and a controller
    // reads nothing until its first transfer, which has a line of its own.
    // A failed step logs one line.
    status = __MapController(controller);
    if (status == OS_EOK) {
        status = __EnableController(controller);
    }

    usched_mtx_lock(&g_lock);
    if (controller->State == GENI_CONTROLLER_STARTING) {
        controller->State = status == OS_EOK ? GENI_CONTROLLER_READY : GENI_CONTROLLER_STOPPING;
    }
    __EndActivity(controller);

    // A failed start gives back what it took. The teardown waits for a job
    // that still waits for the start (GeniControllerWaitReady), and refuses
    // when a teardown that came during the start runs already.
    if (status != OS_EOK) {
        (void)__TeardownController(controller);
    }
    usched_mtx_unlock(&g_lock);
}

oserr_t
GeniControllerUnregister(
    _In_ uuid_t deviceId)
{
    GeniController_t* controller;
    oserr_t           status = OS_ENOENT;

    usched_mtx_lock(&g_lock);
    controller = __FindController(deviceId);
    if (controller != NULL) {
        status = __TeardownController(controller);
    }
    usched_mtx_unlock(&g_lock);
    return status;
}

void
GeniControllersReleaseAll(void)
{
    element_t* element;
    int        tried;

    // A teardown lets go of g_lock, so the list may change under it. The walk
    // starts over after each teardown and skips the controllers this pass
    // has tried. A controller that can't be torn down stays listed, with its
    // line logged by the step that stopped. The module then exits with it:
    // its jobs and its interrupt go with the process.
    usched_mtx_lock(&g_lock);
    g_teardownPass++;
    do {
        tried = 0;
        _foreach(element, &g_controllers) {
            GeniController_t* controller = element->value;

            if (controller->TeardownPass == g_teardownPass) {
                continue;
            }
            controller->TeardownPass = g_teardownPass;
            (void)__TeardownController(controller);
            tried = 1;
            break;
        }
    } while (tried);
    usched_mtx_unlock(&g_lock);
}

oserr_t
GeniControllersHandleEvent(
    _In_ int descriptor)
{
    element_t* element;
    uint32_t   events;
    oserr_t    status = OS_ENOENT;

    // By the time a queued event is handled, its controller may be gone or
    // its descriptor closed. Such an event is not ours any more. A
    // controller whose teardown removes the interrupt, without g_lock, still
    // has the descriptor: the event is ours, but its descriptor is left
    // alone. A working controller with the same descriptor number comes
    // first.
    usched_mtx_lock(&g_lock);
    _foreach(element, &g_controllers) {
        GeniController_t* controller = element->value;

        if (controller->EventDescriptor != descriptor) {
            continue;
        }

        if (controller->State == GENI_CONTROLLER_RELEASING) {
            status = OS_EOK;
            continue;
        }

        events = GeniInterruptTakeEvents(&controller->Interrupt, controller->DeviceId);
        TRACE("geni-i2c: %s: events 0x%x", controller->Path, events);
        if (controller->EngineState == GENI_ENGINE_READY &&
            GeniEngineService(&controller->Engine, events)) {
            usched_cnd_notify_all(&controller->Changed);
        }
        usched_mtx_unlock(&g_lock);
        return OS_EOK;
    }
    usched_mtx_unlock(&g_lock);
    return status;
}

bool
GeniControllerWaitReady(
    _In_ uuid_t deviceId)
{
    GeniController_t* controller;
    struct timespec   deadline;
    bool              ready = false;

    usched_mtx_lock(&g_lock);
    controller = __FindController(deviceId);
    if (controller == NULL || __Deadline(controller, __READY_LIMIT_US, &deadline) != OS_EOK) {
        usched_mtx_unlock(&g_lock);
        return false;
    }

    // The wait is an activity, so the record stays while it waits.
    controller->Activities++;
    while (controller->State == GENI_CONTROLLER_STARTING) {
        if (__Wait(controller, &deadline) == OS_ETIMEOUT) {
            break;
        }
    }
    ready = controller->State == GENI_CONTROLLER_READY;
    __EndActivity(controller);
    usched_mtx_unlock(&g_lock);
    return ready;
}
