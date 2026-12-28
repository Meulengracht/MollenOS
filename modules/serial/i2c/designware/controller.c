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
 * DesignWare I2C controllers: start, stop and transfers. See designware-i2c.h for the lock
 * rule.
 *
 * Start of a controller, in this order, by the start job without the module lock:
 * 1. DevicePrepare. deviced has switched the function on before, and this lets it answer at
 *    BAR0.
 * 2. Map BAR0.
 * 3. Take the timing of the clock line from the ACPI node, or compute it (timing.c).
 * 4. Log the device, then set up the LPSS block and the core (engine.c). A read of a
 *    function without its clock can stop a machine, and the line is then the last one.
 * 5. Set up the interrupt.
 * 6. Give the controller to the I2C library, and tell deviced that it works. deviced then
 *    starts the drivers of the devices that wait for it, so a client always finds it served.
 * There is no DeviceStart. It turns on bus mastering, and the driver moves every byte
 * through the FIFOs.
 *
 * The teardown stops the transfers and goes the other way.
 */

#include <ddk/devices/controller.h>
#include <ddk/devices/resources.h>
#include <ddk/utils.h>
#include <errno.h>
#include <os/usched/mutex.h>
#include <os/usched/usched.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "designware-i2c.h"
#include "registers.h"

// The speed of every bus. The I2C contract carries none, so the driver uses the one that
// the devices of its machines ask for, as the GENI driver does. Linux takes the speed of
// the slowest device in ACPI, and 400 kHz when there is none.
#define __BUS_SPEED DESIGNWARE_SPEED_FAST

// How long the teardown waits for the jobs that use a controller. An aborted transfer ends
// within some milliseconds. The start waits for deviced without a limit of its own.
#define __TEARDOWN_LIMIT_US 6000000U
#define __READY_LIMIT_US    5000000U

static list_t            g_controllers = LIST_INIT;
static struct usched_mtx g_lock;

// g_lock must be held.
static DesignwareController_t*
__FindController(
    _In_ uuid_t deviceId)
{
    return list_find_value(&g_controllers, (void*)(uintptr_t)deviceId);
}

// Tells whether a line of the controller is due: true the first time only. g_lock must be
// held.
static bool
__FirstTime(
    _InOut_ DesignwareController_t* controller,
    _In_    uint32_t                line)
{
    if (controller->Logged & line) {
        return false;
    }
    controller->Logged |= line;
    return true;
}

// Sets a deadline. g_lock must be held.
static oserr_t
__Deadline(
    _InOut_ DesignwareController_t* controller,
    _In_    uint64_t                microseconds,
    _Out_   struct timespec*        deadline)
{
    if (usched_deadline_after_us(microseconds, deadline) == 0) {
        return OS_EOK;
    }

    if (__FirstTime(controller, DESIGNWARE_LOGGED_CLOCK)) {
        ERROR("designware-i2c: %s: reading the monotonic clock failed (%i), later failures are not logged",
              controller->Name, errno);
    }
    return OS_EUNKNOWN;
}

// Waits until the controller changes. g_lock must be held, and is let go meanwhile. Returns
// OS_ETIMEOUT once the deadline has passed.
static oserr_t
__Wait(
    _InOut_ DesignwareController_t* controller,
    _In_    const struct timespec*  deadline)
{
    if (usched_cnd_timedwait(&controller->Changed, &g_lock, deadline) == 0) {
        return OS_EOK;
    }

    if (errno != ETIME && __FirstTime(controller, DESIGNWARE_LOGGED_WAIT)) {
        ERROR("designware-i2c: %s: waiting for the controller failed (%i), later failures are not logged",
              controller->Name, errno);
    }
    return OS_ETIMEOUT;
}

/******************************************************************************
 * Start, without g_lock.
 *****************************************************************************/

// Finds BAR0 among the resources that deviced gives the driver.
static oserr_t
__FindRegisters(
    _InOut_ DesignwareController_t* controller)
{
    struct DeviceResources resources;
    const DeviceIo_t*      range = NULL;
    oserr_t                status;

    status = DeviceGetResources(controller->DeviceId, &resources);
    if (status != OS_EOK) {
        ERROR("designware-i2c: %s: start failed, reading the device resources: %u", controller->Name, status);
        return status;
    }

    for (uint32_t i = 0; i < resources.Count; i++) {
        if (resources.Registers[i].Id == controller->Device->IoSpaces[0].Id) {
            range = &resources.Registers[i];
        }
    }

    if (range == NULL || range->Type != DeviceIoMemoryBased ||
        range->Access.Memory.Length < DESIGNWARE_REGISTERS_END) {
        ERROR("designware-i2c: %s: start failed, BAR0 must be memory of at least 0x%x bytes (type %u, length 0x%zx)",
              controller->Name, DESIGNWARE_REGISTERS_END, range != NULL ? range->Type : DeviceIoInvalid,
              range != NULL && range->Type == DeviceIoMemoryBased ? range->Access.Memory.Length : 0);
        return OS_ENOTSUPPORTED;
    }
    controller->Registers = *range;
    return OS_EOK;
}

// Start steps 1 and 2.
static oserr_t
__MapController(
    _InOut_ DesignwareController_t* controller)
{
    oserr_t status;

    controller->Resources = DESIGNWARE_RESOURCES_PREPARED;
    status = DeviceSetStage(controller->DeviceId, DevicePrepare);
    if (status != OS_EOK) {
        ERROR("designware-i2c: %s: start failed, preparing the device: %u", controller->Name, status);
        return status;
    }

    // Logs its own failure.
    status = __FindRegisters(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = DeviceIoAcquire(&controller->Registers);
    if (status != OS_EOK) {
        ERROR("designware-i2c: %s: start failed, mapping BAR0: %u", controller->Name, status);
        return status;
    }
    controller->Resources = DESIGNWARE_RESOURCES_MAPPED;
    return OS_EOK;
}

// Start steps 3 to 5. Each part logs its own failure.
static oserr_t
__SetUpHardware(
    _InOut_ DesignwareController_t* controller)
{
    DesignwareEngine_t* engine = &controller->Engine;
    oserr_t             status;

    engine->Name = controller->Name;
    engine->Registers = &controller->Registers;
    status = DesignwareTimingQuery(controller->DeviceId, controller->Name, __BUS_SPEED, &engine->Timing);
    if (status != OS_EOK) {
        return status;
    }

    DEBUG("designware-i2c: %s registers at 0x%llx, first access now", controller->Name,
          (unsigned long long)controller->Registers.Access.Memory.PhysicalBase);
    status = DesignwareEngineSetUp(engine);
    if (status != OS_EOK) {
        return status;
    }

    controller->Resources = DESIGNWARE_RESOURCES_INTERRUPT;
    return DesignwareInterruptSetUp(&controller->Interrupt, controller->Device, controller->Name,
                                    &controller->Registers);
}

static void
__LogStart(
    _In_ const DesignwareController_t* controller)
{
    const DesignwareEngine_t* engine = &controller->Engine;

    DEBUG("designware-i2c: %s LPSS 0x%x, core 0x%x version 0x%x, FIFO %u/%u, %u kHz, %s: high %u, low %u, hold 0x%x",
          controller->Name, engine->Capabilities, engine->Type, engine->Version, engine->TransmitDepth,
          engine->ReceiveDepth, DesignwareSpeedHz(engine->Timing.Speed) / 1000U,
          engine->Timing.Source == DESIGNWARE_TIMING_FIRMWARE ? DesignwareSpeedMethod(engine->Timing.Speed) :
          "computed", engine->Timing.High, engine->Timing.Low, engine->Timing.Hold);
}

/******************************************************************************
 * Teardown.
 *****************************************************************************/

// Gives back the last resource that the controller holds. Without g_lock.
static oserr_t
__ReleaseStep(
    _InOut_ DesignwareController_t* controller)
{
    oserr_t status;

    switch (controller->Resources) {
        case DESIGNWARE_RESOURCES_CONTROLLER_KIND:
            status = DeviceControllerDisable(controller->DeviceId, DEVICE_CONTROLLER_I2C);
            if (status != OS_EOK) {
                ERROR("designware-i2c: %s: teardown stopped, deviced did not let the controller go: %u",
                      controller->Name, status);
                return status;
            }
            controller->Resources = DESIGNWARE_RESOURCES_INTERRUPT;
            return OS_EOK;

        case DESIGNWARE_RESOURCES_INTERRUPT:
            // Logs its own failure.
            status = DesignwareInterruptRelease(&controller->Interrupt, controller->Name);
            if (status != OS_EOK) {
                return status;
            }
            controller->Resources = DESIGNWARE_RESOURCES_MAPPED;
            return OS_EOK;

        case DESIGNWARE_RESOURCES_MAPPED:
            status = DeviceIoRelease(&controller->Registers);
            if (status != OS_EOK) {
                ERROR("designware-i2c: %s: teardown stopped, unmapping BAR0 failed: %u", controller->Name, status);
                return status;
            }
            controller->Resources = DESIGNWARE_RESOURCES_PREPARED;
            return OS_EOK;

        default:
            status = DeviceSetStage(controller->DeviceId, DeviceStop);
            if (status != OS_EOK) {
                ERROR("designware-i2c: %s: teardown stopped, stopping the device failed: %u", controller->Name, status);
                return status;
            }
            controller->Resources = DESIGNWARE_RESOURCES_NONE;
            return OS_EOK;
    }
}

// Waits until no job uses the controller. g_lock must be held.
static oserr_t
__StopActivities(
    _InOut_ DesignwareController_t* controller)
{
    struct timespec deadline;
    oserr_t         status;

    controller->State = DESIGNWARE_CONTROLLER_STOPPING;
    usched_cnd_notify_all(&controller->Changed);

    status = __Deadline(controller, __TEARDOWN_LIMIT_US, &deadline);
    if (status != OS_EOK) {
        return status;
    }

    // A running transfer takes g_lock.
    usched_mtx_unlock(&g_lock);
    status = I2CControllerRemove(&controller->Contract, &deadline);
    usched_mtx_lock(&g_lock);
    while (status == OS_EOK && controller->Activities != 0) {
        if (__Wait(controller, &deadline) == OS_ETIMEOUT && controller->Activities != 0) {
            status = OS_ETIMEOUT;
        }
    }

    if (status != OS_EOK) {
        ERROR("designware-i2c: %s: a job still used the controller after %u ms, it is kept with its resources",
              controller->Name, __TEARDOWN_LIMIT_US / 1000U);
    }
    return status;
}

// Takes a controller down and frees it. One that can't be taken down is kept. g_lock must
// be held, and is let go while deviced is asked.
static void
__TeardownController(
    _InOut_ DesignwareController_t* controller)
{
    oserr_t status;

    // Logs its own failure.
    status = __StopActivities(controller);
    if (status != OS_EOK) {
        controller->State = DESIGNWARE_CONTROLLER_KEPT;
        return;
    }

    controller->State = DESIGNWARE_CONTROLLER_RELEASING;
    usched_mtx_unlock(&g_lock);

    // The core of a controller that was given up may still be on. A failure is no reason to
    // stop here, as the release of the interrupt turns its delivery off first.
    if (controller->Engine.State != DESIGNWARE_ENGINE_UNTOUCHED) {
        status = DesignwareEngineQuiet(&controller->Engine);
        if (status != OS_EOK) {
            WARNING("designware-i2c: %s: disabling the core failed (%u), the teardown goes on", controller->Name,
                    status);
        }
    }

    // A step logs its own failure.
    status = OS_EOK;
    while (status == OS_EOK && controller->Resources != DESIGNWARE_RESOURCES_NONE) {
        status = __ReleaseStep(controller);
    }

    usched_mtx_lock(&g_lock);
    if (status != OS_EOK) {
        controller->State = DESIGNWARE_CONTROLLER_KEPT;
        return;
    }
    list_remove(&g_controllers, &controller->Header);
    DesignwareFreeDevice(controller->Device);
    free(controller);
}

/******************************************************************************
 * Transfers, with g_lock held.
 *****************************************************************************/

// Waits until the transfer is over. Returns OS_ETIMEOUT at the deadline, and OS_ECANCELLED
// when the controller stops.
static oserr_t
__WaitRun(
    _InOut_ DesignwareController_t* controller,
    _In_    const struct timespec*  deadline)
{
    while (controller->Run.State == DESIGNWARE_RUN_ACTIVE) {
        if (controller->State != DESIGNWARE_CONTROLLER_READY) {
            return OS_ECANCELLED;
        }
        if (__Wait(controller, deadline) == OS_ETIMEOUT && controller->Run.State == DESIGNWARE_RUN_ACTIVE) {
            return OS_ETIMEOUT;
        }
    }
    return OS_EOK;
}

// Logs how a transfer failed, once for each kind of failure.
static void
__LogFailure(
    _InOut_ DesignwareController_t* controller,
    _In_    uint64_t                limitUs)
{
    const DesignwareRun_t* run = &controller->Run;
    uint32_t               address = run->Transfer->Messages[0].Address;
    DesignwareSnapshot_t   snapshot;

    if (run->Result == DESIGNWARE_RESULT_SUCCESS || !__FirstTime(controller, 1U << run->Result)) {
        return;
    }

    switch (run->Result) {
        case DESIGNWARE_RESULT_ADDRESS_NACK:
        case DESIGNWARE_RESULT_DATA_NACK:
            // A device that is not there is normal.
            DEBUG("designware-i2c: %s address 0x%x: %s, later ones are not logged", controller->Name, address,
                  DesignwareResultName(run->Result));
            break;
        case DESIGNWARE_RESULT_TIMEOUT:
            // Raw events that the mask lets through mean that no interrupt came.
            DesignwareEngineSnapshot(&controller->Engine, &snapshot);
            WARNING("designware-i2c: %s address 0x%x: timed out (limit %llu ms, raw events 0x%x, mask 0x%x, status "
                    "0x%x), the core is set up again, later ones are not logged", controller->Name, address,
                    (unsigned long long)(limitUs / 1000U), snapshot.RawEvents, snapshot.EventMask, snapshot.Status);
            break;
        default:
            WARNING("designware-i2c: %s address 0x%x: %s (abort source 0x%x), later ones are not logged",
                    controller->Name, address, DesignwareResultName(run->Result), run->AbortSource);
            break;
    }
}

// Runs a transfer on the core and leaves the core disabled.
static oserr_t
__RunTransfer(
    _InOut_ DesignwareController_t* controller,
    _InOut_ I2CTransfer_t*          transfer)
{
    DesignwareEngine_t* engine = &controller->Engine;
    DesignwareRun_t*    run = &controller->Run;
    uint64_t            limitUs = DesignwareTransferLimitUs(transfer, DesignwareSpeedHz(engine->Timing.Speed));
    struct timespec     deadline;
    oserr_t             status;
    oserr_t             endStatus;

    status = __Deadline(controller, limitUs, &deadline);
    if (status != OS_EOK) {
        return status;
    }

    status = DesignwareEngineStart(engine, run, transfer);
    if (status == OS_EOK) {
        status = __WaitRun(controller, &deadline);
    }
    if (status == OS_ETIMEOUT) {
        run->Result = DESIGNWARE_RESULT_TIMEOUT;
        status = OS_EOK;
    }

    // A transfer that was stopped or never started did not succeed. Its result says why, so
    // it needs no line.
    if (status != OS_EOK) {
        run->Result = DESIGNWARE_RESULT_ABORTED;
    } else {
        __LogFailure(controller, limitUs);
    }
    DesignwareTransferReport(run);

    // A core that ended the transfer by itself is only disabled. In every other case it may
    // still run, so it is aborted and set up again.
    endStatus = OS_EOK;
    if (status == OS_EOK && run->State == DESIGNWARE_RUN_ENDED && run->Result != DESIGNWARE_RESULT_TIMEOUT) {
        endStatus = DesignwareEngineEnd(engine);
    }
    if (status != OS_EOK || run->State != DESIGNWARE_RUN_ENDED || run->Result == DESIGNWARE_RESULT_TIMEOUT ||
        endStatus != OS_EOK) {
        // Logs its own failure. Later transfers are refused then.
        (void)DesignwareEngineRecover(engine);
    }
    run->State = DESIGNWARE_RUN_IDLE;
    run->Transfer = NULL;

    if (status == OS_EOK && run->Result == DESIGNWARE_RESULT_NO_ANSWER) {
        return OS_EDEVFAULT;
    }
    return status;
}

// Runs a transfer for the I2C library, which lets one at a time through and keeps the
// controller until it returns.
static oserr_t
__Transfer(
    _In_    void*          context,
    _InOut_ I2CTransfer_t* transfer)
{
    DesignwareController_t* controller = context;
    oserr_t                 status;

    usched_mtx_lock(&g_lock);
    if (controller->State != DESIGNWARE_CONTROLLER_READY) {
        usched_mtx_unlock(&g_lock);
        return OS_ECANCELLED;
    }

    if (controller->Engine.State != DESIGNWARE_ENGINE_READY) {
        usched_mtx_unlock(&g_lock);
        return OS_EDEVFAULT;
    }

    status = DesignwareTransferCheck(transfer);
    if (status == OS_EOK) {
        status = __RunTransfer(controller, transfer);
    } else if (__FirstTime(controller, DESIGNWARE_LOGGED_REFUSED)) {
        DEBUG("designware-i2c: %s refuses a transfer to more than one address, later ones are not logged",
              controller->Name);
    }
    usched_mtx_unlock(&g_lock);
    return status;
}

/******************************************************************************
 * The calls of main.c.
 *****************************************************************************/

void
DesignwareControllersInitialize(void)
{
    usched_mtx_init(&g_lock, USCHED_MUTEX_PLAIN);
}

void
DesignwareFreeDevice(
    _In_ BusDevice_t* device)
{
    free(device->Base.Identification.Description);
    free(device->Base.Identification.Manufacturer);
    free(device->Base.Identification.Product);
    free(device->Base.Identification.Revision);
    free(device->Base.Identification.Serial);
    free(device);
}

// Makes the record of a controller and lists it. Returns NULL when that failed, which is
// logged.
static DesignwareController_t*
__AddController(
    _In_ BusDevice_t* device)
{
    DesignwareController_t* controller;

    controller = calloc(1, sizeof(DesignwareController_t));
    if (controller == NULL) {
        ERROR("designware-i2c %u: no memory for the controller", device->Base.Id);
        return NULL;
    }

    ELEMENT_INIT(&controller->Header, (void*)(uintptr_t)device->Base.Id, controller);
    controller->DeviceId = device->Base.Id;
    controller->Device = device;
    controller->State = DESIGNWARE_CONTROLLER_STARTING;
    // The start is an activity, so a teardown that comes now waits for it.
    controller->Activities = 1;
    snprintf(controller->Name, sizeof(controller->Name), "%u:%u:%u.%u", device->Segment, device->Bus, device->Slot,
             device->Function);
    usched_cnd_init(&controller->Changed);

    usched_mtx_lock(&g_lock);
    if (__FindController(controller->DeviceId) != NULL) {
        usched_mtx_unlock(&g_lock);
        WARNING("designware-i2c: %s: the device is registered already", controller->Name);
        free(controller);
        return NULL;
    }
    list_append(&g_controllers, &controller->Header);
    usched_mtx_unlock(&g_lock);
    return controller;
}

// Start step 6. A teardown that came meanwhile has changed the state, and the controller
// must not be served any more.
static oserr_t
__ServeController(
    _InOut_ DesignwareController_t* controller)
{
    oserr_t status;

    usched_mtx_lock(&g_lock);
    if (controller->State != DESIGNWARE_CONTROLLER_STARTING) {
        usched_mtx_unlock(&g_lock);
        return OS_ECANCELLED;
    }
    controller->State = DESIGNWARE_CONTROLLER_READY;
    I2CControllerAdd(&controller->Contract, controller->DeviceId, controller->Name, __Transfer, controller);
    usched_mtx_unlock(&g_lock);

    status = DeviceControllerEnable(controller->DeviceId, DEVICE_CONTROLLER_I2C);
    if (status != OS_EOK) {
        ERROR("designware-i2c: %s: start failed, deviced did not accept the I2C controller: %u", controller->Name,
              status);
        return status;
    }
    controller->Resources = DESIGNWARE_RESOURCES_CONTROLLER_KIND;
    return OS_EOK;
}

void
DesignwareControllerRegister(
    _In_ BusDevice_t* device)
{
    DesignwareController_t* controller;
    oserr_t                 status;

    controller = __AddController(device);
    if (controller == NULL) {
        DesignwareFreeDevice(device);
        return;
    }

    // Each step logs its own failure.
    status = __MapController(controller);
    if (status == OS_EOK) {
        status = __SetUpHardware(controller);
    }
    if (status == OS_EOK) {
        __LogStart(controller);
        status = __ServeController(controller);
    }

    usched_mtx_lock(&g_lock);
    controller->Activities--;
    usched_cnd_notify_all(&controller->Changed);
    // A teardown that came during the start does the rest.
    if (status != OS_EOK && (controller->State == DESIGNWARE_CONTROLLER_STARTING ||
                             controller->State == DESIGNWARE_CONTROLLER_READY)) {
        __TeardownController(controller);
    }
    usched_mtx_unlock(&g_lock);
}

// Finds a controller that no teardown has tried yet. g_lock must be held.
static DesignwareController_t*
__FindActive(void)
{
    element_t* element;

    _foreach(element, &g_controllers) {
        DesignwareController_t* controller = element->value;

        if (controller->State == DESIGNWARE_CONTROLLER_STARTING || controller->State == DESIGNWARE_CONTROLLER_READY) {
            return controller;
        }
    }
    return NULL;
}

void
DesignwareControllersReleaseAll(void)
{
    DesignwareController_t* controller;

    // A teardown lets go of g_lock, so the list may change. The search starts over then.
    usched_mtx_lock(&g_lock);
    controller = __FindActive();
    while (controller != NULL) {
        __TeardownController(controller);
        controller = __FindActive();
    }
    usched_mtx_unlock(&g_lock);
}

oserr_t
DesignwareControllersHandleEvent(
    _In_ int descriptor)
{
    element_t* element;
    oserr_t    status = OS_ENOENT;

    usched_mtx_lock(&g_lock);
    _foreach(element, &g_controllers) {
        DesignwareController_t* controller = element->value;

        if (controller->Interrupt.State == DESIGNWARE_INTERRUPT_NONE ||
            controller->Interrupt.EventDescriptor != descriptor) {
            continue;
        }

        // The start job and the teardown job use the registers without the lock. The event is
        // ours all the same, as gracht would take its descriptor for a client.
        status = OS_EOK;
        if (controller->State != DESIGNWARE_CONTROLLER_READY && controller->State != DESIGNWARE_CONTROLLER_STOPPING) {
            break;
        }

        DesignwareInterruptTakeEvent(&controller->Interrupt, controller->Name);
        if (DesignwareEngineService(&controller->Engine, &controller->Run)) {
            usched_cnd_notify_all(&controller->Changed);
        }
        break;
    }
    usched_mtx_unlock(&g_lock);
    return status;
}

bool
DesignwareControllerWaitReady(
    _In_ uuid_t deviceId)
{
    DesignwareController_t* controller;
    struct timespec         deadline;
    bool                    isReady;

    usched_mtx_lock(&g_lock);
    controller = __FindController(deviceId);
    if (controller == NULL || __Deadline(controller, __READY_LIMIT_US, &deadline) != OS_EOK) {
        usched_mtx_unlock(&g_lock);
        return false;
    }

    // The wait is an activity, so the record stays meanwhile.
    controller->Activities++;
    while (controller->State == DESIGNWARE_CONTROLLER_STARTING) {
        if (__Wait(controller, &deadline) == OS_ETIMEOUT) {
            break;
        }
    }
    isReady = controller->State == DESIGNWARE_CONTROLLER_READY;
    controller->Activities--;
    usched_cnd_notify_all(&controller->Changed);
    usched_mtx_unlock(&g_lock);
    return isReady;
}
