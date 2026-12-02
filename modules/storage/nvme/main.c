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
 * NVM Express driver module: device add and remove, the module lock, the
 * interrupt event, the driver protocol and the storage protocol. See
 * docs/nvme-driver-design.md.
 *
 * Each controller is brought up by its worker (worker.c), which registers
 * one disk per supported namespace with filed. The storage handlers find a
 * disk by its device ID. They take the module lock, submit commands and
 * return. The interrupt event answers the requests: stat, reads, writes and
 * flushes. While the worker resets a controller, reads, writes and flushes
 * are answered OS_EBUSY.
 *
 * Every controller is in g_controllers while it is live. A controller whose
 * teardown did not finish moves to g_keptControllers and stays there, with
 * its memory, until the module ends. The most common case is a controller
 * that never reported that it stopped.
 */

#define __TRACE
#include <ddk/convert.h>
#include <ddk/utils.h>
#include <errno.h>
#include <gracht/server.h>
#include <io.h>
#include <ioctl.h>
#include <ioset.h>
#include <os/usched/mutex.h>
#include <stdlib.h>
#include <string.h>

#include <ctt_driver_service_server.h>
#include <ctt_storage_service_server.h>

#include "nvme.h"

extern gracht_server_t* __crt_get_module_server(void);

static list_t            g_controllers = LIST_INIT;
static list_t            g_keptControllers = LIST_INIT;
static struct usched_mtx g_lock;

static NvmeController_t*
__CreateController(
    _In_ BusDevice_t* device)
{
    NvmeController_t* controller;

    controller = calloc(1, sizeof(NvmeController_t));
    if (controller == NULL) {
        return NULL;
    }
    ELEMENT_INIT(&controller->Header, (void*)(uintptr_t)device->Base.Id, controller);
    controller->Device = device;
    controller->Lock = &g_lock;
    controller->State = NvmeControllerStarting;
    controller->Setup = NvmeSetupNone;
    controller->WorkerJob = UUID_INVALID;
    controller->EventDescriptor = -1;
    usched_cnd_init(&controller->WorkerCondition);
    list_construct(&controller->Namespaces);
    return controller;
}

static void
__RegisterDevice(
    _In_ const struct sys_device* sysDevice)
{
    BusDevice_t*      device = (BusDevice_t*)from_sys_device(sysDevice);
    NvmeController_t* controller;
    oserr_t           status;

    if (device == NULL) {
        ERROR("NVMe: reading the device description failed");
        return;
    }
    if (device->Base.Length != sizeof(BusDevice_t) || device->Type != BusTypePci) {
        ERROR("NVMe %u: the controller must be a PCI device", device->Base.Id);
        free(device);
        return;
    }
    if (list_find_value(&g_controllers, (void*)(uintptr_t)device->Base.Id) != NULL ||
        list_find_value(&g_keptControllers, (void*)(uintptr_t)device->Base.Id) != NULL) {
        WARNING("NVMe %u: the device is already registered", device->Base.Id);
        free(device);
        return;
    }

    controller = __CreateController(device);
    if (controller == NULL) {
        ERROR("NVMe %u: allocating the controller failed", device->Base.Id);
        free(device);
        return;
    }

    // The worker brings the controller up in its own job, as that waits on
    // the hardware. The controller is listed first, so the interrupt event
    // finds it once the admin queue is running.
    list_append(&g_controllers, &controller->Header);
    status = NvmeWorkerStart(controller);
    if (status != OS_EOK) {
        list_remove(&g_controllers, &controller->Header);
        free(controller->Device);
        free(controller);
    }
}

// Stops the worker and tears the controller down. The controller must not
// be on any list. A controller whose teardown does not finish is kept.
static oserr_t
__RemoveController(
    _In_ NvmeController_t* controller)
{
    oserr_t status;

    // A worker that may still run keeps the controller in use.
    status = NvmeWorkerStop(controller);
    if (status != OS_EOK) {
        ERROR("NVMe %u: the worker did not stop, the controller and its memory are kept: %u",
            controller->Device->Base.Id, status);
        list_append(&g_keptControllers, &controller->Header);
        return status;
    }

    // filed stops using the disks before the controller goes. Requests it
    // already sent are answered by the teardown. Only a working controller
    // still has registered disks here: one that stopped answering
    // (NvmeControllerStopUnresponsive) or failed its resets has unregistered
    // them as gone already.
    NvmeNamespaceUnregisterAll(controller, SYS_STORAGE_UNREGISTER_REASON_DRIVER_STOPPING);

    status = NvmeControllerDestroy(controller);
    if (status != OS_EOK) {
        ERROR("NVMe %u: the teardown did not finish, the controller and its memory are kept: %u",
            controller->Device->Base.Id, status);
        list_append(&g_keptControllers, &controller->Header);
        return status;
    }

    TRACE("NVMe %u: removed", controller->Device->Base.Id);
    free(controller->Device);
    free(controller);
    return OS_EOK;
}

oserr_t
OnLoad(void)
{
    int result;

    usched_mtx_init(&g_lock, USCHED_MUTEX_PLAIN);

    // deviced uses the driver protocol to register and remove controllers.
    // filed uses the storage protocol for the disks.
    result = gracht_server_register_protocol(__crt_get_module_server(), &ctt_driver_server_protocol);
    if (result) {
        ERROR("NVMe: registering the driver protocol failed: %i", result);
        return OS_EUNKNOWN;
    }
    result = gracht_server_register_protocol(__crt_get_module_server(), &ctt_storage_server_protocol);
    if (result) {
        ERROR("NVMe: registering the storage protocol failed: %i", result);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

void
OnUnload(void)
{
    NvmeController_t* controller;

    usched_mtx_lock(&g_lock);
    while (g_controllers.head != NULL) {
        controller = g_controllers.head->value;
        list_remove(&g_controllers, &controller->Header);
        (void)__RemoveController(controller);
    }
    usched_mtx_unlock(&g_lock);
}

// Takes the event counter, so the event is not raised again for the same
// signal. The counter is 0 or 1. A signal on another core can raise it just
// before the check and queue its event just after, so an empty counter is
// normal. libc does not set errno when the read fails, so errno is cleared
// first.
static void
__TakeEvent(
    _In_ NvmeController_t* controller)
{
    unsigned int signal;
    int          raised = 0;

    if (ioctl(controller->EventDescriptor, FIONREAD, &raised)) {
        WARNING("NVMe %u: querying the interrupt event failed: %i", controller->Device->Base.Id, errno);
    } else if (raised > 0) {
        errno = 0;
        if (read(controller->EventDescriptor, &signal, sizeof(signal)) != sizeof(signal)) {
            WARNING("NVMe %u: taking the raised interrupt event failed: %i", controller->Device->Base.Id, errno);
        }
    }
}

static oserr_t
__OnEvent(
    _In_ struct ioset_event* event)
{
    NvmeController_t* controller;

    // The controller may be removed while this event waits for the lock, so
    // it is looked up by its deviced ID. A kept controller may still raise
    // interrupts. Its event is taken and nothing else is done.
    controller = list_find_value(&g_controllers, event->data.context);
    if (controller == NULL) {
        controller = list_find_value(&g_keptControllers, event->data.context);
        if (controller == NULL) {
            return OS_ENOENT;
        }
        
        if (controller->EventDescriptor >= 0) {
            __TakeEvent(controller);
        }
        return OS_EOK;
    }

    // The counter is taken before the queues are drained, so an interrupt
    // during the drain raises a new event.
    __TakeEvent(controller);

    // The admin queue exists from the memory step on. Before that no
    // interrupt can come from the controller. The I/O completion queue is
    // drained once it was created, until the controller is disabled.
    if (controller->Setup >= NvmeSetupMemory) {
        NvmeAdminHandleCompletions(controller);
    }
    if (controller->Setup >= NvmeSetupIoQueues) {
        NvmeRequestHandleCompletions(controller);
    }
    NvmeInterruptUnmask(controller);

    // The event belongs to the controller, also when nothing was found. Any
    // other result would make the module loop pass the descriptor to the
    // IPC server.
    return OS_EOK;
}

oserr_t
OnEvent(
    _In_ struct ioset_event* event)
{
    oserr_t status;

    // IPC events must reach gracht without waiting for the module lock. The
    // worker may hold it while it waits for an answer from the event loop.
    if (event == NULL || !(event->events & IOSETSYN)) {
        return OS_ENOENT;
    }

    usched_mtx_lock(&g_lock);
    status = __OnEvent(event);
    usched_mtx_unlock(&g_lock);
    return status;
}

oserr_t
OnUnregister(
    _In_ Device_t* device)
{
    NvmeController_t* controller;
    oserr_t           status;

    usched_mtx_lock(&g_lock);
    controller = list_find_value(&g_controllers, (void*)(uintptr_t)device->Id);
    if (controller == NULL) {
        // A kept controller cannot be released, as it may still use its memory.
        status = OS_ENOENT;
        if (list_find_value(&g_keptControllers, (void*)(uintptr_t)device->Id) != NULL) {
            status = OS_EBUSY;
        }
        usched_mtx_unlock(&g_lock);
        return status;
    }
    list_remove(&g_controllers, &controller->Header);
    status = __RemoveController(controller);
    usched_mtx_unlock(&g_lock);
    return status;
}

void
ctt_driver_register_device_invocation(
    _In_ struct gracht_message*   message,
    _In_ const struct sys_device* device)
{
    (void)message;

    usched_mtx_lock(&g_lock);
    __RegisterDevice(device);
    usched_mtx_unlock(&g_lock);
}

void
ctt_driver_get_device_protocols_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId)
{
    // Nothing is published. The disks reach filed through sys_storage
    // register (namespace.c).
    (void)message;
    (void)deviceId;
}

// Finds a disk by its device ID on a ready controller, or on one that is
// being reset (the request functions answer OS_EBUSY then). A controller
// that is being removed, failed or unresponsive has unregistered its disks,
// so they count as unknown.
static NvmeNamespace_t*
__FindDisk(
    _In_  uuid_t             deviceId,
    _Out_ NvmeController_t** controllerOut)
{
    foreach (element, &g_controllers) {
        NvmeController_t* controller = element->value;
        NvmeNamespace_t*  ns;

        if (controller->State != NvmeControllerReady && controller->State != NvmeControllerResetting) {
            continue;
        }
        ns = NvmeNamespaceFind(controller, deviceId);
        if (ns != NULL) {
            *controllerOut = controller;
            return ns;
        }
    }
    return NULL;
}

void
ctt_storage_stat_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId)
{
    struct sys_disk_descriptor descriptor = { 0 };
    NvmeController_t*          controller;
    NvmeNamespace_t*           ns;
    oserr_t                    status = OS_ENOENT;
    int                        result;

    usched_mtx_lock(&g_lock);
    ns = __FindDisk(deviceId, &controller);
    if (ns != NULL) {
        to_sys_disk_descriptor_ddk(&ns->Descriptor, &descriptor);
        status = OS_EOK;
    }
    result = ctt_storage_stat_response(message, status, &descriptor);
    usched_mtx_unlock(&g_lock);
    if (result) {
        WARNING("NVMe: answering the stat of disk %u failed: %i", deviceId, result);
    }
}

void
ctt_storage_transfer_invocation(
    _In_ struct gracht_message*            message,
    _In_ const uuid_t                      deviceId,
    _In_ const enum sys_transfer_direction direction,
    _In_ const unsigned int                sectorLow,
    _In_ const unsigned int                sectorHigh,
    _In_ const struct sys_shm_transfer*    buffer,
    _In_ const size_t                      sectorCount)
{
    NvmeController_t* controller;
    NvmeNamespace_t*  ns;
    oserr_t           status;
    int               result;

    if (direction != SYS_TRANSFER_DIRECTION_READ && direction != SYS_TRANSFER_DIRECTION_WRITE) {
        status = OS_EINVALPARAMS;
        goto answer;
    }

    usched_mtx_lock(&g_lock);
    ns = __FindDisk(deviceId, &controller);
    if (ns == NULL) {
        usched_mtx_unlock(&g_lock);
        status = OS_ENOENT;
        goto answer;
    }

    // On OS_EOK the request was deferred and is answered when it ends.
    status = NvmeRequestTransfer(
        controller,
        ns,
        message,
        direction == SYS_TRANSFER_DIRECTION_WRITE,
        ((uint64_t)sectorHigh << 32) | sectorLow,
        sectorCount,
        buffer
    );
    usched_mtx_unlock(&g_lock);
    if (status == OS_EOK) {
        return;
    }

answer:
    result = ctt_storage_transfer_response(message, status, 0);
    if (result) {
        WARNING("NVMe: answering a transfer of disk %u failed: %i", deviceId, result);
    }
}

void
ctt_storage_flush_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId)
{
    NvmeController_t* controller;
    NvmeNamespace_t*  ns;
    oserr_t           status = OS_ENOENT;
    int               result;

    usched_mtx_lock(&g_lock);
    ns = __FindDisk(deviceId, &controller);
    if (ns != NULL) {
        // On OS_EOK the flush was answered or deferred.
        status = NvmeRequestFlush(controller, ns, message);
    }
    usched_mtx_unlock(&g_lock);
    if (status == OS_EOK) {
        return;
    }

    result = ctt_storage_flush_response(message, status);
    if (result) {
        WARNING("NVMe: answering a flush of disk %u failed: %i", deviceId, result);
    }
}

void
ctt_driver_ioctl_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const unsigned int     request,
    _In_ const uint8_t*         data,
    _In_ const uint32_t         count)
{
    int result;

    (void)deviceId;
    (void)request;
    (void)data;
    (void)count;
    result = ctt_driver_ioctl_response(message, NULL, 0, OS_ENOTSUPPORTED);
    if (result) {
        WARNING("NVMe: answering a driver ioctl failed: %i", result);
    }
}

// The DDK's device client calls these for deviced events. The driver does
// not subscribe to any, so both are empty, as in virtio-blk and SDHCI.
void sys_device_event_protocol_device_invocation(void) { }
void sys_device_event_device_update_invocation(void) { }
