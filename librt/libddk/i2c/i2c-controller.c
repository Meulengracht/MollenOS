/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * Shared I2C library: the controllers of a module and the calls that wait for
 * them. See i2c-controller.h.
 */

#include <ddk/utils.h>
#include <errno.h>
#include <os/usched/mutex.h>
#include <os/usched/usched.h>

#include <ddk/i2c/i2c-controller.h>

// How long a call waits for another one to free the bus. How many may wait at
// once is in i2c-controller.h. A transfer that holds the bus ends within the
// limits of its driver, so the longest answer is this wait plus the longest
// transfer. See contracts/i2c.gr.
#define __BUS_WAIT_LIMIT_US 4000000U

// Lines of a controller that are logged once, as bits of
// I2CController_t.Logged. Both could repeat with every call.
#define __LOGGED_CLOCK 0x01U
#define __LOGGED_WAIT  0x02U

static list_t            g_controllers = LIST_INIT;
static struct usched_mtx g_lock;

void
I2CControllersInitialize(void)
{
    usched_mtx_init(&g_lock, USCHED_MUTEX_PLAIN);
}

// g_lock must be held.
static I2CController_t*
__FindController(
    _In_ uuid_t deviceId)
{
    return list_find_value(&g_controllers, (void*)(uintptr_t)deviceId);
}

// Tells whether a line of the controller is due: true the first time only.
// g_lock must be held.
static bool
__FirstTime(
    _InOut_ I2CController_t* controller,
    _In_    uint32_t         line)
{
    if (controller->Logged & line) {
        return false;
    }
    controller->Logged |= line;
    return true;
}

// Waits on the controller's condition until the deadline. g_lock must be
// held. Returns OS_ETIMEOUT once the deadline has passed.
static oserr_t
__Wait(
    _InOut_ I2CController_t*       controller,
    _In_    const struct timespec* deadline)
{
    if (usched_cnd_timedwait(&controller->Changed, &g_lock, deadline) == 0) {
        return OS_EOK;
    }

    if (errno != ETIME && __FirstTime(controller, __LOGGED_WAIT)) {
        ERROR("%s: %s: waiting for the bus failed (%i), later failures are not logged",
              I2CLogTag(), controller->Name, errno);
    }
    return OS_ETIMEOUT;
}

// Counts the calls of one caller that wait for the bus. g_lock must be held.
static uint32_t
__CountWaiting(
    _In_ const I2CController_t* controller,
    _In_ uint64_t               caller)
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

// Removes one waiting call of a caller. The entries of one caller are alike,
// so the first one found goes, and the last entry takes its place. Each
// waiting call adds one entry for its caller before it waits and removes one
// when it stops waiting, so an entry of the caller is always there. g_lock
// must be held.
static void
__StopWaiting(
    _InOut_ I2CController_t* controller,
    _In_    uint64_t         caller)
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

// Waits for the bus, at most __BUS_WAIT_LIMIT_US. While it waits, the call is
// one of the controller's waiting calls, under its caller. Returns OS_EOK with
// the bus taken, OS_EBUSY after the limit, OS_ECANCELLED when the controller
// stops. g_lock must be held.
static oserr_t
__TakeBus(
    _InOut_ I2CController_t* controller,
    _In_    uint64_t         caller)
{
    struct timespec deadline;
    oserr_t         status = OS_EOK;

    if (usched_deadline_after_us(__BUS_WAIT_LIMIT_US, &deadline) != 0) {
        if (__FirstTime(controller, __LOGGED_CLOCK)) {
            ERROR("%s: %s: reading the monotonic clock failed (%i), later failures are not logged",
                  I2CLogTag(), controller->Name, errno);
        }
        return OS_EUNKNOWN;
    }

    // Every way out of the wait passes __StopWaiting below: the bus is
    // free, the limit ran out, or the controller stops.
    controller->WaitingCallers[controller->Waiting++] = caller;
    while (controller->Bus == I2C_BUS_BUSY && controller->State == I2C_CONTROLLER_SERVING) {
        if (__Wait(controller, &deadline) == OS_ETIMEOUT && controller->Bus == I2C_BUS_BUSY) {
            status = OS_EBUSY;
            break;
        }
    }
    __StopWaiting(controller, caller);

    if (status == OS_EOK && controller->State != I2C_CONTROLLER_SERVING) {
        status = OS_ECANCELLED;
    }
    if (status == OS_EOK) {
        controller->Bus = I2C_BUS_BUSY;
    }
    return status;
}

oserr_t
I2CControllerRun(
    _In_    uuid_t         deviceId,
    _InOut_ I2CTransfer_t* transfer)
{
    I2CController_t* controller;
    oserr_t          status;

    usched_mtx_lock(&g_lock);
    controller = __FindController(deviceId);
    if (controller == NULL || controller->State != I2C_CONTROLLER_SERVING) {
        usched_mtx_unlock(&g_lock);
        return OS_ENOENT;
    }

    // Each waiting call holds a receive buffer of the module's IPC server,
    // so the queue of one controller is kept short. One caller may take
    // only part of it, so other clients of the bus still get a place.
    if (controller->Waiting >= I2C_WAITING_LIMIT ||
        __CountWaiting(controller, transfer->Caller) >= I2C_WAITING_PER_CALLER) {
        usched_mtx_unlock(&g_lock);
        return OS_EBUSY;
    }

    // From here on I2CControllerRemove waits for this call, so the record
    // and the driver's context stay.
    controller->Users++;
    status = __TakeBus(controller, transfer->Caller);
    if (status == OS_EOK) {
        usched_mtx_unlock(&g_lock);
        status = controller->Transfer(controller->Context, transfer);
        usched_mtx_lock(&g_lock);
        controller->Bus = I2C_BUS_FREE;
    }
    controller->Users--;
    usched_cnd_notify_all(&controller->Changed);
    usched_mtx_unlock(&g_lock);
    return status;
}

void
I2CControllerAdd(
    _InOut_ I2CController_t*      controller,
    _In_    uuid_t                deviceId,
    _In_    const char*           name,
    _In_    I2CTransferFunction_t transfer,
    _In_    void*                 context)
{
    ELEMENT_INIT(&controller->Header, (void*)(uintptr_t)deviceId, controller);
    controller->DeviceId = deviceId;
    controller->Name = name;
    controller->Transfer = transfer;
    controller->Context = context;
    usched_cnd_init(&controller->Changed);

    usched_mtx_lock(&g_lock);
    controller->State = I2C_CONTROLLER_SERVING;
    list_append(&g_controllers, &controller->Header);
    usched_mtx_unlock(&g_lock);
}

oserr_t
I2CControllerRemove(
    _InOut_ I2CController_t*       controller,
    _In_    const struct timespec* deadline)
{
    usched_mtx_lock(&g_lock);
    if (controller->State == I2C_CONTROLLER_REMOVED) {
        usched_mtx_unlock(&g_lock);
        return OS_EOK;
    }

    controller->State = I2C_CONTROLLER_STOPPING;
    usched_cnd_notify_all(&controller->Changed);
    while (controller->Users != 0) {
        if (__Wait(controller, deadline) == OS_ETIMEOUT && controller->Users != 0) {
            usched_mtx_unlock(&g_lock);
            return OS_ETIMEOUT;
        }
    }

    list_remove(&g_controllers, &controller->Header);
    controller->State = I2C_CONTROLLER_REMOVED;
    usched_mtx_unlock(&g_lock);
    return OS_EOK;
}
