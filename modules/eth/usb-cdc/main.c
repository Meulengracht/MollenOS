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
 * USB CDC Ethernet module entry points. This file has the list of adapters,
 * the events lock, the worker job, the handlers of the events the USB host
 * controller driver sends, and the handlers the module runtime and the
 * device manager call.
 *
 * Two locks meet here. The adapter lock of the shared Ethernet code is held
 * around every call into an adapter. The events lock is the only lock the
 * event handlers take (see events.h). The list of adapters is changed with
 * both locks held, so either one is enough to walk it.
 *
 * Every job that makes a request for an adapter holds the adapter lock until it
 * is done with the adapter, also while it waits for the answer. So a removal
 * that has the lock knows that no other job uses the adapter.
 */

#include <ctt_driver_service_server.h>
#include <ctt_netadapter_service.h>
#include <ctt_usbhost_service_client.h>
#include <ddk/convert/device.h>
#include <usb/convert.h>
#include <os/syslog.h>
#include <internal/_utils.h>
#include <os/usched/cond.h>
#include <os/usched/job.h>
#include <os/usched/mutex.h>
#include <os/usched/usched.h>
#include <errno.h>
#include <ioset.h>
#include <stdlib.h>

#include "usb-cdc.h"

// The worker runs when an event left work, and at least this often. The
// regular pass tries again what failed before, like the restart of a stalled
// interrupt endpoint.
#define USBCDC_WORKER_INTERVAL_US (1000U * USEC_PER_MSEC)

// How often the unload tries to stop the adapters, one second apart. Each try
// waits for the answers of the controller driver itself. After the last one
// the module ends anyway: the packet memory belongs to the client, and what
// the controller driver has mapped stays valid until that driver lets go.
#define USBCDC_UNLOAD_ATTEMPTS    3U
#define USBCDC_UNLOAD_INTERVAL_US (1000U * USEC_PER_MSEC)

/**
 * @brief Whether the worker has been asked to run a pass.
 */
enum __WorkerWork {
    __WORKER_IDLE,
    __WORKER_WORK_PENDING
};

static list_t            g_adapters = LIST_INIT;
static struct usched_mtx g_eventsLock;
static struct usched_cnd g_workerWake;
static enum __WorkerWork g_work = __WORKER_IDLE;
static uuid_t            g_worker = UUID_INVALID;

void
UsbCdcEventsLock(void)
{
    usched_mtx_lock(&g_eventsLock);
}

void
UsbCdcEventsUnlock(void)
{
    usched_mtx_unlock(&g_eventsLock);
}

void
UsbCdcEventsWakeWorker(void)
{
    g_work = __WORKER_WORK_PENDING;
    usched_cnd_notify_one(&g_workerWake);
}

/**
 * Free a device description made by from_sys_device, which copies every
 * identification string.
 */
static void
__FreeDescriptor(
    _In_ UsbDevice_t* device)
{
    free(device->Base.Identification.Description);
    free(device->Base.Identification.Manufacturer);
    free(device->Base.Identification.Product);
    free(device->Base.Identification.Revision);
    free(device->Base.Identification.Serial);
    free(device);
}

// Takes an adapter out of the list and frees it. The adapter must have been
// destroyed. The caller holds the adapter lock.
static void
__ReleaseAdapter(
    _In_ UsbCdcAdapter_t* adapter)
{
    UsbCdcEventsLock();
    list_remove(&g_adapters, &adapter->Header);
    UsbCdcEventsUnlock();

    __FreeDescriptor(adapter->Device);
    free(adapter);
}

// Waits until an event left work or the regular interval has passed.
static void
__WaitForWork(void)
{
    struct timespec deadline;

    UsbCdcEventsLock();
    if (g_work == __WORKER_IDLE) {
        if (usched_deadline_after_us(USBCDC_WORKER_INTERVAL_US, &deadline) != 0) {
            // Without the clock the worker still runs for every event. Only
            // the regular pass is lost.
            WARNING_ONCE(usbcdc_worker_clock,
                "USB CDC: reading the monotonic clock for the worker wait failed: %i", errno);
            usched_cnd_wait(&g_workerWake, &g_eventsLock);
        } else {
            // Both a wake-up and the deadline end the wait, and a pass
            // follows either way.
            (void)usched_cnd_timedwait(&g_workerWake, &g_eventsLock, &deadline);
        }
    }
    g_work = __WORKER_IDLE;
    UsbCdcEventsUnlock();
}

static void
__Worker(
    _In_ void* unused,
    _In_ void* cancellation)
{
    (void)unused;

    while (!usched_is_cancelled(cancellation)) {
        __WaitForWork();

        EthernetLock();
        foreach (element, &g_adapters) {
            UsbCdcAdapterProcess(element->value);
        }
        EthernetUnlock();
    }
}

// The results of the transfers on the pipes of this driver's adapters. Runs
// on the event loop job and must not take the adapter lock.
static void
__OnPipeResults(
    _In_ gracht_client_t*                  client,
    _In_ void*                             context,
    _In_ const uint32_t                    pipeId,
    _In_ const uint32_t                    round,
    _In_ const struct ctt_usb_pipe_result* results,
    _In_ const uint32_t                    results_count)
{
    (void)client;
    (void)context;

    UsbCdcEventsLock();
    foreach (element, &g_adapters) {
        if (UsbCdcAdapterStoreResults(element->value, pipeId, round, results, results_count)) {
            UsbCdcEventsWakeWorker();
            break;
        }
    }
    UsbCdcEventsUnlock();
}

// One packet from the interrupt endpoint of an adapter. Runs on the event
// loop job and must not take the adapter lock.
static void
__OnTransferStatus(
    _In_ gracht_client_t*                   client,
    _In_ void*                              context,
    _In_ const uuid_t                       transferId,
    _In_ const enum ctt_usb_transfer_status status,
    _In_ const size_t                       dataIndex)
{
    (void)client;
    (void)context;

    UsbCdcEventsLock();
    foreach (element, &g_adapters) {
        if (UsbCdcAdapterStoreTransfer(element->value, transferId, to_usbcode(status), dataIndex)) {
            UsbCdcEventsWakeWorker();
            break;
        }
    }
    UsbCdcEventsUnlock();
}

static const struct ctt_usbhost_client_events g_usbhostEvents = {
    .transfer_status = __OnTransferStatus,
    .pipe_results = __OnPipeResults
};

oserr_t
OnLoad(void)
{
    oserr_t status;

    usched_mtx_init(&g_eventsLock, USCHED_MUTEX_PLAIN);
    usched_cnd_init(&g_workerWake);

    status = EthernetServiceInitialize();
    if (status != OS_EOK) {
        ERROR("USB CDC: setting up the common Ethernet service failed: %u", status);
        return status;
    }

    if (gracht_server_register_protocol(EthernetServer(), &ctt_driver_server_protocol)) {
        ERROR("USB CDC: registering the driver protocol failed");
        return OS_EUNKNOWN;
    }

    if (ctt_usbhost_client_register(GetGrachtClient(), &g_usbhostEvents)) {
        ERROR("USB CDC: registering the handlers of the usbhost events failed: %i", errno);
        return OS_EUNKNOWN;
    }

    status = UsbInitialize();
    if (status != OS_EOK) {
        ERROR("USB CDC: setting up the USB client library failed: %u", status);
        return status;
    }

    g_worker = usched_job_queue(__Worker, NULL);
    if (g_worker == UUID_INVALID) {
        ERROR("USB CDC: starting the worker failed");
        return OS_EOOM;
    }
    return OS_EOK;
}

// Destroys every adapter that can be stopped. Returns the number that is
// left. The caller holds the adapter lock.
static int
__DestroyAdapters(void)
{
    element_t* element = list_front(&g_adapters);
    element_t* next;
    oserr_t    status;

    while (element != NULL) {
        // The element is freed with its adapter.
        next = element->next;
        status = UsbCdcAdapterDestroy(element->value, DeviceRemoveLeaving);
        if (status == OS_EOK) {
            __ReleaseAdapter(element->value);
        }
        element = next;
    }
    return list_count(&g_adapters);
}

void
OnUnload(void)
{
    int exitCode;
    int left = 0;

    // usched_job_join always writes the exit code, so it needs a variable
    // even though the value is not used. The join fails only for a job ID
    // the scheduler does not know, which is logged, and unloading goes on.
    if (g_worker != UUID_INVALID) {
        usched_job_cancel(g_worker);
        UsbCdcEventsLock();
        UsbCdcEventsWakeWorker();
        UsbCdcEventsUnlock();
        if (usched_job_join(g_worker, &exitCode) != 0) {
            WARNING("USB CDC: waiting for the worker to end failed");
        }
        g_worker = UUID_INVALID;
    }

    for (uint32_t attempt = 0; attempt < USBCDC_UNLOAD_ATTEMPTS; attempt++) {
        EthernetLock();
        left = __DestroyAdapters();
        EthernetUnlock();
        if (left == 0 || attempt + 1 == USBCDC_UNLOAD_ATTEMPTS) {
            break;
        }
        if (usched_job_sleep_us(USBCDC_UNLOAD_INTERVAL_US) != 0) {
            WARNING("USB CDC unload: the wait before the next try failed (errno %i)", errno);
            break;
        }
    }

    if (left != 0) {
        ERROR("USB CDC unload: %i adapters could not be stopped, the USB controller driver keeps "
              "their packet memory mapped", left);
        // A removal that waits for the adapter lock can still free a buffer of
        // these adapters, so the pool of the buffers must stay.
        return;
    }
    UsbCleanup();
}

oserr_t
OnEvent(
    _In_ struct ioset_event* event)
{
    // The driver has no interrupt. Every event belongs to the gracht server.
    (void)event;
    return OS_ENOTSUPPORTED;
}

oserr_t
OnDeviceRemove(
    _In_ uuid_t                  deviceId,
    _In_ enum DeviceRemoveReason reason)
{
    UsbCdcAdapter_t* adapter;
    oserr_t          status;

    // The setup of the device, the worker and the calls of the client hold this
    // lock over all of their waits. deviced sends the device before its removal,
    // and jobs get the lock in the order they asked for it. So a setup that
    // still runs ends first. It leaves the adapter in the list, or none when it
    // failed.
    EthernetLock();
    adapter = list_find_value(&g_adapters, (void*)(uintptr_t)deviceId);
    if (adapter == NULL) {
        EthernetUnlock();
        return OS_ENOENT;
    }

    status = UsbCdcAdapterDestroy(adapter, reason);
    if (status != OS_EOK) {
        ERROR("USB CDC %u: letting the device go failed: %u", deviceId, status);
        EthernetUnlock();
        return status;
    }

    // From here on no job of the driver can find the adapter.
    __ReleaseAdapter(adapter);
    EthernetUnlock();
    DEBUG("USB CDC %u: the device is gone, the driver let it go", deviceId);
    return OS_EOK;
}

void
ctt_driver_register_device_invocation(
    _In_ struct gracht_message*   message,
    _In_ const struct sys_device* description)
{
    UsbCdcAdapter_t* adapter;
    UsbDevice_t*     device;
    oserr_t          status;
    (void)message;

    // Only a USB device can be an adapter of this driver.
    if (description->content_type != SYS_DEVICE_CONTENT_USB) {
        return;
    }

    device = (UsbDevice_t*)from_sys_device(description);
    if (device == NULL) {
        ERROR("USB CDC: converting a USB device description failed");
        return;
    }

    // The adapter lock is held until the adapter is ready, so the protocol
    // query of the device manager, which takes it as well, waits for that.
    EthernetLock();
    status = UsbCdcAdapterCreate(device, &adapter);
    if (status != OS_EOK) {
        // UsbCdcAdapterCreate has logged why.
        __FreeDescriptor(device);
        EthernetUnlock();
        return;
    }

    // The adapter is in the list before its link reports start, so the
    // handler of the events finds it from the first report on.
    UsbCdcEventsLock();
    list_append(&g_adapters, &adapter->Header);
    UsbCdcEventsUnlock();

    status = UsbCdcAdapterStart(adapter);
    if (status != OS_EOK) {
        ERROR("USB CDC %u: starting the link reports failed (%u), the adapter is not used", device->Base.Id, status);
        status = UsbCdcAdapterDestroy(adapter, DeviceRemoveLeaving);
        if (status == OS_EOK) {
            __ReleaseAdapter(adapter);
        } else {
            // Without a session nothing can keep the destroy from working.
            // If it fails anyway, the unload tries again.
            ERROR("USB CDC %u: removing the adapter failed: %u", device->Base.Id, status);
        }
        EthernetUnlock();
        return;
    }

    // The first pass of the worker stores the link state for the client.
    UsbCdcEventsLock();
    UsbCdcEventsWakeWorker();
    UsbCdcEventsUnlock();
    EthernetUnlock();
}

void
ctt_driver_get_device_protocols_invocation(
    _In_ struct gracht_message* message,
    _In_ uuid_t                 deviceId)
{
    EthernetLock();
    if (EthernetFindDevice(deviceId) != NULL) {
        ctt_driver_event_device_protocol_single(
            EthernetServer(), message->client,
            deviceId,
            "netadapter",
            SERVICE_CTT_NETADAPTER_ID
        );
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
    (void)deviceId;
    (void)request;
    (void)data;
    (void)count;
    ctt_driver_ioctl_response(message, NULL, 0, OS_ENOTSUPPORTED);
}
