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
 * e1000e module entry points. This file holds the list of controllers, the
 * poll worker that calls into process.c for each of them, and the handlers the
 * module runtime and the device manager call. The runtime also passes on the
 * wake-ups of the interrupts. It takes the adapter lock around
 * every call into the driver. What the driver does on each pass is decided in
 * process.c.
 */

#include <ctt_driver_service_server.h>
#include <sys_device_service_client.h>
#include <ddk/convert/device.h>
#include <ddk/time.h>
#include <os/syslog.h>
#include <ioset.h>
#include <os/usched/job.h>
#include <stdlib.h>

#include <ddk/eth/netadapter.h>
#include "e1000e.h"

// Time between teardown attempts while the module unloads. Unloading must not
// finish before every card is confirmed stopped, so it keeps trying. The steps
// inside a teardown log their own failures, so this stays at a second to keep
// the log readable.
#define E1000E_UNLOAD_RETRY_INTERVAL_MS 1000U
// Failed unload attempts between two log lines. With the interval above that
// is one line about every ten seconds.
#define E1000E_UNLOAD_LOG_INTERVAL 10U

// Every controller this module drives, protected by the adapter lock. The key
// is the device ID. A controller stays here until its teardown has finished.
static list_t g_controllers = LIST_INIT;
static uuid_t g_worker = UUID_INVALID;

/**
 * Free a device description made by from_sys_device, which copies every
 * identification string.
 */
static void
__FreeDescriptor(
    _In_ BusDevice_t* device)
{
    free(device->Base.Identification.Description);
    free(device->Base.Identification.Manufacturer);
    free(device->Base.Identification.Product);
    free(device->Base.Identification.Revision);
    free(device->Base.Identification.Serial);
    free(device);
}

/**
 * Take a destroyed controller off the list and free it with its device
 * description. The caller must hold the adapter lock, and the controller must
 * be in E1000E_STATE_DESTROYED.
 */
static void
__ReleaseController(
    _In_ E1000eController_t* controller)
{
    list_remove(&g_controllers, &controller->Header);
    __FreeDescriptor(controller->Device);
    free(controller);
}

/**
 * Tear down and free every controller. One that fails stays on the list, and
 * the others are still torn down. A controller whose card is gone stays on the
 * list for good (E1000E_STATE_ABANDONED). The caller must hold the adapter
 * lock.
 * @return OS_EOK when nothing is left to do. Otherwise the last teardown
 *         error, and the call can be made again.
 */
static oserr_t
__DestroyAll(void)
{
    element_t*          element = g_controllers.head;
    E1000eController_t* controller;
    oserr_t             status;
    oserr_t             result = OS_EOK;

    // Releasing a controller frees its list element, so the next element is
    // read first.
    while (element != NULL) {
        controller = element->value;
        element = element->next;

        // E1000eControllerDestroy logs the step that failed.
        status = E1000eControllerDestroy(controller);
        if (controller->State == E1000E_STATE_ABANDONED) {
            continue;
        }
        if (status != OS_EOK) {
            result = status;
            continue;
        }
        __ReleaseController(controller);
    }
    return result;
}

/**
 * Run one pass of the poll worker over every controller. The caller must hold
 * the adapter lock.
 * @return Milliseconds to wait before the next pass, which is the shortest
 *         wait that any controller asked for.
 */
static uint32_t
__PollOnce(void)
{
    element_t*          element = g_controllers.head;
    E1000eController_t* controller;
    uint32_t            interval = E1000E_IDLE_INTERVAL_MS;
    uint32_t            wanted;

    // A pass can finish a teardown that failed earlier. The controller must
    // then be freed here, so the next element is read first.
    while (element != NULL) {
        controller = element->value;
        element = element->next;

        wanted = E1000eControllerProcess(controller);
        if (wanted < interval) {
            interval = wanted;
        }
        if (controller->State == E1000E_STATE_DESTROYED) {
            __ReleaseController(controller);
        }
    }
    return interval;
}

static void
__Poll(
    _In_ void* unused,
    _In_ void* cancellation)
{
    uint32_t interval;
    oserr_t  status;
    (void)unused;

    while (!usched_is_cancelled(cancellation)) {
        EthernetLock();
        interval = __PollOnce();
        EthernetUnlock();

        // Without any way to wait the worker would spin, so it ends.
        status = E1000eWaitUs(interval * USEC_PER_MSEC);
        if (status != OS_EOK) {
            ERROR("e1000e: the poll worker cannot wait (%u) and stops, frames and links are no longer handled", status);
            return;
        }
    }
}

oserr_t
OnLoad(void)
{
    oserr_t status;

    status = EthernetServiceInitialize();
    if (status != OS_EOK) {
        ERROR("e1000e: setting up the common Ethernet service failed: %u", status);
        return status;
    }

    if (gracht_server_register_protocol(EthernetServer(), &ctt_driver_server_protocol)) {
        ERROR("e1000e: registering the driver protocol failed");
        return OS_EUNKNOWN;
    }

    g_worker = usched_job_queue(__Poll, NULL);
    if (g_worker == UUID_INVALID) {
        ERROR("e1000e: starting the poll worker failed");
        return OS_EOOM;
    }
    return OS_EOK;
}

void
OnUnload(void)
{
    oserr_t  status;
    uint32_t attempts;
    int      exitCode;

    // usched_job_join always writes the exit code, so it needs a variable even
    // though the value is not used. The join fails only for a job ID that the
    // scheduler does not know. Teardown must still stop the hardware, so the
    // failure is logged and unloading goes on.
    if (g_worker != UUID_INVALID) {
        usched_job_cancel(g_worker);
        if (usched_job_join(g_worker, &exitCode) != 0) {
            WARNING("e1000e: waiting for the poll worker to end failed");
        }
        g_worker = UUID_INVALID;
    }

    // Do not exit until every card is confirmed stopped. The wait has no end,
    // so it is logged when it starts and then now and then.
    for (attempts = 0; ; attempts++) {
        EthernetLock();
        status = __DestroyAll();
        EthernetUnlock();
        if (status == OS_EOK) {
            break;
        }

        if (attempts == 0) {
            ERROR("e1000e unload: teardown failed (%u), waiting for the cards to stop", status);
        } else if (attempts % E1000E_UNLOAD_LOG_INTERVAL == 0) {
            WARNING("e1000e unload: still waiting for the cards to stop after %u attempts (%u)",
                attempts + 1, status);
        }

        // E1000eWaitUs logs its failure. The next attempt then comes at once.
        (void)E1000eWaitUs(E1000E_UNLOAD_RETRY_INTERVAL_MS * USEC_PER_MSEC);
    }

    if (attempts != 0) {
        WARNING("e1000e unload: teardown finished after %u failed attempts", attempts);
    }
}

oserr_t
OnEvent(
    _In_ struct ioset_event* event)
{
    E1000eController_t* controller;
    oserr_t             status = OS_ENOENT;

    if (event == NULL || !(event->events & IOSETSYN)) {
        return OS_ENOENT;
    }

    // An event that belongs to no controller goes on to the gracht server. A
    // controller can be gone by the time its last event is handled.
    EthernetLock();
    foreach(element, &g_controllers) {
        controller = element->value;
        if (E1000eInterruptIsEvent(controller, event->data.iod)) {
            E1000eControllerProcessInterrupt(controller);
            status = OS_EOK;
            break;
        }
    }
    EthernetUnlock();
    return status;
}

/**
 * Create a controller for a device and put it on the list. The device
 * description belongs to the controller afterwards, or is freed on failure.
 * The caller must hold the adapter lock.
 */
static void
__AddController(
    _In_ BusDevice_t* device)
{
    E1000eController_t* controller;
    oserr_t             status;

    if (list_find(&g_controllers, (void*)(uintptr_t)device->Base.Id) != NULL) {
        WARNING("e1000e %u: the device is already registered", device->Base.Id);
        __FreeDescriptor(device);
        return;
    }

    controller = calloc(1, sizeof(E1000eController_t));
    if (controller == NULL) {
        ERROR("e1000e %u: allocating the controller failed", device->Base.Id);
        __FreeDescriptor(device);
        return;
    }
    ELEMENT_INIT(&controller->Header, (uintptr_t)device->Base.Id, controller);
    list_append(&g_controllers, &controller->Header);

    // A failed creation leaves partial state behind. Tear it down right away.
    // If that fails too, the poll worker tries again later.
    status = E1000eControllerCreate(controller, device);
    if (status != OS_EOK) {
        ERROR("e1000e %u: setting up the device failed: %u", device->Base.Id, status);
        status = E1000eControllerShutdown(controller);
        if (status == OS_EOK) {
            __ReleaseController(controller);
        }
    }
}

oserr_t
OnDeviceRemove(
    _In_ uuid_t                  deviceId,
    _In_ enum DeviceRemoveReason reason)
{
    // The devices of this driver are not removed while the system runs.
    (void)deviceId;
    (void)reason;
    return OS_ENOTSUPPORTED;
}

void
ctt_driver_register_device_invocation(
    _In_ struct gracht_message*   message,
    _In_ const struct sys_device* description)
{
    BusDevice_t* device;
    (void)message;

    // Only PCI devices can be this card. Other descriptions are not ours.
    if (description->content_type != SYS_DEVICE_CONTENT_BUS) {
        return;
    }

    device = (BusDevice_t*)from_sys_device(description);
    if (device == NULL) {
        ERROR("e1000e: converting a bus device description failed");
        return;
    }
    if (device->Type != BusTypePci) {
        ERROR("e1000e %u: the device is not a PCI device (bus type %u)", device->Base.Id, device->Type);
        __FreeDescriptor(device);
        return;
    }

    EthernetLock();
    __AddController(device);
    EthernetUnlock();
}

void
ctt_driver_get_device_protocols_invocation(
    _In_ struct gracht_message* message,
    _In_ uuid_t                 deviceId)
{
    int result;

    // Only a published adapter offers the netadapter protocol.
    EthernetLock();
    if (EthernetFindDevice(deviceId) != NULL) {
        result = ctt_driver_event_device_protocol_single(
            EthernetServer(), message->client,
            deviceId,
            "netadapter",
            SERVICE_CTT_NETADAPTER_ID
        );
        if (result) {
            WARNING("e1000e %u: announcing the netadapter protocol failed: %i", deviceId, result);
        }
    }
    EthernetUnlock();
}

void
ctt_driver_ioctl_invocation(
    _In_ struct gracht_message* message,
    _In_ uuid_t                 deviceId,
    _In_ unsigned int           request,
    _In_ const uint8_t*         data,
    _In_ uint32_t               count)
{
    int result;
    (void)deviceId;
    (void)request;
    (void)data;
    (void)count;

    result = ctt_driver_ioctl_response(message, NULL, 0, OS_ENOTSUPPORTED);
    if (result) {
        WARNING("e1000e: answering a driver ioctl failed: %i", result);
    }
}
