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
 * VirtIO-GPU module entry points
 * - Registers the PCI driver, inhibits syslogd framebuffer drawing before
 *   resetting the device, drives the worker job and interrupt event handler,
 *   and announces the display protocol.
 * - Locking: g_lock guards g_device and display-common. OnEvent never takes
 *   g_lock so command waits holding g_lock can receive interrupt wakeups.
 */

#include <ctt_display_service.h>
#include <ctt_driver_service_server.h>
#include <ddk/convert/device.h>
#include <errno.h>
#include <gracht/link/vali.h>
#include <internal/_gracht.h>
#include <internal/_utils.h>
#include <io.h>
#include <ioctl.h>
#include <ioset.h>
#include <os/services/lookup.h>
#include <os/syslog.h>
#include <os/usched/cond.h>
#include <os/usched/job.h>
#include <os/usched/usched.h>
#include <stdlib.h>
#include <sys_log_service_client.h>

#include "device.h"

extern gracht_server_t* __crt_get_module_server(void);

#define __PROTOCOL_NAME   "display"
#define __RETRY_SLEEP_US  (USEC_PER_SEC / 60U)
#define __UNLOAD_STEPS    (4U * DISPLAY_MAX_SESSIONS)

/**
 * Condition-variable wakeup signal shared between interrupt events, display
 * requests, and the worker job.
 */
struct __Signal {
    struct usched_mtx Lock;
    struct usched_cnd Wakeup;
    int               Pending;
};

static struct VirtioGpuDevice g_device;
static struct usched_mtx      g_lock;
static struct __Signal        g_workerSignal;
static struct __Signal        g_irqSignal;
static enum VirtioGpuDeviceStage g_stage = VirtioGpuStageEmpty;
static enum VirtioGpuSysLogState g_sysLog = VirtioGpuSysLogDrawing;
static uuid_t                 g_worker = UUID_INVALID;
static uuid_t                 g_sessionCleanup = UUID_INVALID;

static void
__FreeBusDevice(
    _In_ BusDevice_t* busDevice)
{
    if (busDevice == NULL) {
        return;
    }
    free(busDevice->Base.Identification.Description);
    free(busDevice->Base.Identification.Manufacturer);
    free(busDevice->Base.Identification.Product);
    free(busDevice->Base.Identification.Revision);
    free(busDevice->Base.Identification.Serial);
    free(busDevice);
}

static void
__SignalOne(
    _InOut_ struct __Signal* signal)
{
    usched_mtx_lock(&signal->Lock);
    signal->Pending = 1;
    usched_cnd_notify_one(&signal->Wakeup);
    usched_mtx_unlock(&signal->Lock);
}

static void
__WakeWorker(void)
{
    __SignalOne(&g_workerSignal);
}

static void
__WaitWorker(void)
{
    usched_mtx_lock(&g_workerSignal.Lock);
    while (g_workerSignal.Pending == 0) {
        usched_cnd_wait(&g_workerSignal.Wakeup, &g_workerSignal.Lock);
    }
    g_workerSignal.Pending = 0;
    usched_mtx_unlock(&g_workerSignal.Lock);
}

static oserr_t
__WaitQueue(
    _In_ struct VirtioGpuDevice* device,
    _In_ uint64_t                deadlineNs)
{
    struct timespec deadline;
    int             result;

    (void)device;
    deadline.tv_sec = (time_t)(deadlineNs / NSEC_PER_SEC);
    deadline.tv_nsec = (long)(deadlineNs % NSEC_PER_SEC);

    usched_mtx_lock(&g_irqSignal.Lock);
    if (g_irqSignal.Pending == 0) {
        result = usched_cnd_timedwait(&g_irqSignal.Wakeup, &g_irqSignal.Lock, &deadline);
        if (result != 0 && errno == ETIME) {
            usched_mtx_unlock(&g_irqSignal.Lock);
            return OS_ETIMEOUT;
        }
    }
    g_irqSignal.Pending = 0;
    usched_mtx_unlock(&g_irqSignal.Lock);
    return OS_EOK;
}

static void
__SleepForRetry(void)
{
    if (usched_job_sleep_us(__RETRY_SLEEP_US) != 0) {
        WARNING_ONCE(virtio_gpu_sleep, "virtio-gpu: sleeping before retry failed: %i", errno);
    }
}

DDK_IRQ_HANDLER
irqstatus_t
OnFastInterrupt(
    _In_ InterruptFunctionTable_t* interruptTable,
    _In_ InterruptResourceTable_t* resourceTable)
{
    VirtioGpuInterruptResource_t* resource =
        (VirtioGpuInterruptResource_t*)INTERRUPT_RESOURCE(resourceTable, 0);
    DeviceIo_t* ioSpace = INTERRUPT_IOSPACE(resourceTable, 0);
    uint8_t     status;

    // MSI-X uses one vector for queue completions and configuration changes.
    if (resource->MsixEnabled) {
        status = VIRTIO_ISR_QUEUE_INTERRUPT | VIRTIO_ISR_CONFIG_INTERRUPT;
    } else {
        status = (uint8_t)interruptTable->ReadIoSpace(
            ioSpace,
            resource->IsrOffset,
            sizeof(uint8_t)
        );
    }
    if (status == 0U) {
        return IRQSTATUS_NOT_HANDLED;
    }

    atomic_fetch_or(&resource->PendingStatus, status);
    interruptTable->EventSignal(resourceTable->HandleResource);
    return IRQSTATUS_HANDLED;
}

static oserr_t
__InhibitSysLog(void)
{
    struct vali_link_message message;
    uuid_t                   sysLog = OSServiceGetSysLog();
    oserr_t                  answer = OS_EOK;
    oserr_t                  status;

    if (sysLog == UUID_INVALID) {
        ERROR("virtio-gpu: syslog service is not available");
        return OS_ENOENT;
    }

    message = (struct vali_link_message)VALI_MSG_INIT_HANDLE(sysLog);
    if (sys_log_inhibit(GetGrachtClient(), &message.base) != 0) {
        ERROR("virtio-gpu: sending inhibit to syslogd failed: errno %i", errno);
        return OS_EPROTOCOL;
    }

    // Mark asked right after send because syslogd may stop even if the reply is lost.
    g_sysLog = VirtioGpuSysLogAsked;
    status = __GrachtAwaitCompleted(GetGrachtClient(), &message.base, GRACHT_AWAIT_ASYNC);
    if (status != OS_EOK) {
        ERROR("virtio-gpu: waiting for syslogd inhibit answer failed: %u", status);
        return status;
    }
    if (sys_log_inhibit_result(GetGrachtClient(), &message.base, &answer) != 0) {
        ERROR("virtio-gpu: reading syslogd inhibit answer failed: errno %i", errno);
        return OS_EPROTOCOL;
    }
    if (answer != OS_EOK) {
        ERROR("virtio-gpu: syslogd refused inhibit: %u", answer);
    }
    return answer;
}

static void
__UninhibitSysLog(void)
{
    struct vali_link_message message;

    if (g_sysLog != VirtioGpuSysLogAsked) {
        return;
    }
    message = (struct vali_link_message)VALI_MSG_INIT_HANDLE(OSServiceGetSysLog());
    if (sys_log_uninhibit(GetGrachtClient(), &message.base) != 0) {
        ERROR("virtio-gpu: sending uninhibit to syslogd failed: errno %i", errno);
        return;
    }
    g_sysLog = VirtioGpuSysLogDrawing;
}

static oserr_t
__AnnounceProtocol(void)
{
    int result;

    result = ctt_driver_event_device_protocol_all(
        __crt_get_module_server(),
        g_device.DeviceId,
        __PROTOCOL_NAME,
        SERVICE_CTT_DISPLAY_ID
    );
    if (result != 0) {
        ERROR("virtio-gpu %u: announcing display protocol failed: %i", g_device.DeviceId, result);
        return OS_EPROTOCOL;
    }
    return OS_EOK;
}

static void
__WorkerJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    (void)argument;
    while (!usched_is_cancelled(cancellationToken)) {
        __WaitWorker();
        usched_mtx_lock(&g_lock);
        VirtioGpuServiceStep(&g_device);
        usched_mtx_unlock(&g_lock);
    }
}

static oserr_t
__RunStartSteps(
    _In_ BusDevice_t* busDevice)
{
    oserr_t status;

    status = VirtioGpuReadClock(&g_device.StartedAt);
    if (status != OS_EOK) {
        ERROR("virtio-gpu %u: reading clock failed: %u", g_device.DeviceId, status);
        return status;
    }

    // Stop syslogd from writing to the GOP framebuffer before resetting the device.
    status = __InhibitSysLog();
    if (status != OS_EOK) {
        return status;
    }

    status = VirtioGpuHardwareStart(&g_device, busDevice);
    if (status != OS_EOK) {
        return status;
    }

    status = VirtioGpuSessionHandlesStart(&g_device, &g_sessionCleanup);
    if (status != OS_EOK) {
        return status;
    }

    status = VirtioGpuServiceStart(&g_device);
    if (status != OS_EOK) {
        return status;
    }

    return __AnnounceProtocol();
}

static void
__Start(
    _In_ BusDevice_t* busDevice)
{
    oserr_t status;
    oserr_t undoStatus;

    g_device.BusDevice = busDevice;
    g_device.DeviceId = busDevice->Base.Id;
    g_device.Server = __crt_get_module_server();
    g_device.Authenticate = DisplayAuthenticateVali;
    g_device.ModuleLock = &g_lock;
    g_device.ReadClock = VirtioGpuReadClock;
    g_device.WakeWorker = __WakeWorker;
    g_device.WaitQueue = __WaitQueue;

    status = __RunStartSteps(busDevice);
    if (status == OS_EOK) {
        g_stage = VirtioGpuStageServing;
        return;
    }

    ERROR("virtio-gpu %u: start failed: %u", g_device.DeviceId, status);
    g_stage = VirtioGpuStageStopped;
    SessionHandleServiceStop(&g_device.SessionHandles);

    undoStatus = VirtioGpuServiceStop(&g_device);
    if (undoStatus != OS_EOK) {
        ERROR("virtio-gpu %u: stopping display service after failed start failed: %u",
              g_device.DeviceId, undoStatus);
    }

    undoStatus = VirtioGpuHardwareStop(&g_device);
    if (undoStatus != OS_EOK) {
        ERROR("virtio-gpu %u: stopping hardware after failed start failed: %u",
              g_device.DeviceId, undoStatus);
    }
    __UninhibitSysLog();
    __FreeBusDevice(g_device.BusDevice);
    g_device.BusDevice = NULL;
}

static oserr_t
__JoinJob(
    _InOut_ uuid_t*     job,
    _In_    const char* name)
{
    int exitCode = 0;

    if (*job == UUID_INVALID) {
        return OS_EOK;
    }
    if (usched_job_join(*job, &exitCode) != 0) {
        ERROR("virtio-gpu: joining %s failed: %i", name, errno);
        return OS_EUNKNOWN;
    }
    *job = UUID_INVALID;
    return OS_EOK;
}

static void
__StopDisplayService(void)
{
    uint32_t step;
    oserr_t  status;

    for (step = 0; step < __UNLOAD_STEPS; step++) {
        usched_mtx_lock(&g_lock);
        status = VirtioGpuServiceStop(&g_device);
        if (status == OS_EBUSY) {
            VirtioGpuServiceStep(&g_device);
        }
        usched_mtx_unlock(&g_lock);
        if (status != OS_EBUSY) {
            return;
        }
        __SleepForRetry();
    }
    ERROR("virtio-gpu %u: display service remained busy during unload", g_device.DeviceId);
}

oserr_t
OnLoad(void)
{
    int result;

    usched_mtx_init(&g_lock, USCHED_MUTEX_PLAIN);
    usched_mtx_init(&g_workerSignal.Lock, USCHED_MUTEX_PLAIN);
    usched_cnd_init(&g_workerSignal.Wakeup);
    usched_mtx_init(&g_irqSignal.Lock, USCHED_MUTEX_PLAIN);
    usched_cnd_init(&g_irqSignal.Wakeup);
    g_device.EventDescriptor = -1;
    atomic_init(&g_device.ConfigEvent, 0);

    g_worker = usched_job_queue(__WorkerJob, NULL);
    if (g_worker == UUID_INVALID) {
        ERROR("virtio-gpu: queueing worker job failed");
        return OS_EOOM;
    }

    result = gracht_server_register_protocol(__crt_get_module_server(), &ctt_driver_server_protocol);
    if (result != 0) {
        ERROR("virtio-gpu: registering driver protocol failed: %i", result);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

void
OnUnload(void)
{
    oserr_t status;

    usched_mtx_lock(&g_lock);
    g_stage = VirtioGpuStageStopped;
    SessionHandleServiceStop(&g_device.SessionHandles);
    usched_mtx_unlock(&g_lock);

    if (g_worker != UUID_INVALID && usched_job_cancel(g_worker) != 0) {
        ERROR("virtio-gpu: cancelling worker failed: %i", errno);
        return;
    }
    __WakeWorker();
    if (__JoinJob(&g_worker, "worker") != OS_EOK ||
        __JoinJob(&g_sessionCleanup, "session handle cleanup job") != OS_EOK) {
        return;
    }
    SessionHandleServiceClose(&g_device.SessionHandles);

    __StopDisplayService();

    usched_mtx_lock(&g_lock);
    status = VirtioGpuHardwareStop(&g_device);
    if (status != OS_EOK) {
        ERROR("virtio-gpu %u: hardware stop failed during unload: %u", g_device.DeviceId, status);
    }
    __FreeBusDevice(g_device.BusDevice);
    g_device.BusDevice = NULL;
    usched_mtx_unlock(&g_lock);

    __UninhibitSysLog();
}

oserr_t
OnEvent(
    _In_ struct ioset_event* event)
{
    unsigned int signal = 0;
    uint8_t      status;
    int          raised = 0;

    // Never acquire g_lock here: a job holding g_lock may be waiting inside
    // __WaitQueue for this interrupt notification.
    if (event == NULL || !(event->events & IOSETSYN) ||
        event->data.context != &g_device) {
        return OS_ENOENT;
    }

    if (ioctl(g_device.EventDescriptor, FIONREAD, &raised) != 0) {
        WARNING("virtio-gpu %u: querying interrupt event failed: %i", g_device.DeviceId, errno);
    } else if (raised > 0) {
        errno = 0;
        if (read(g_device.EventDescriptor, &signal, sizeof(signal)) != (int)sizeof(signal)) {
            WARNING("virtio-gpu %u: reading interrupt event failed: %i", g_device.DeviceId, errno);
        }
    }

    status = (uint8_t)atomic_exchange(&g_device.InterruptResource.PendingStatus, 0);
    if ((status & VIRTIO_ISR_QUEUE_INTERRUPT) != 0U) {
        __SignalOne(&g_irqSignal);
    }
    if ((status & VIRTIO_ISR_CONFIG_INTERRUPT) != 0U) {
        atomic_store(&g_device.ConfigEvent, 1);
        __WakeWorker();
    }
    return OS_EOK;
}

oserr_t
OnDeviceRemove(
    _In_ uuid_t                  deviceId,
    _In_ enum DeviceRemoveReason reason)
{
    (void)deviceId;
    (void)reason;
    return OS_ENOTSUPPORTED;
}

void
ctt_driver_register_device_invocation(
    _In_ struct gracht_message*   message,
    _In_ const struct sys_device* device)
{
    BusDevice_t* busDevice;

    (void)message;
    busDevice = (BusDevice_t*)from_sys_device(device);
    if (busDevice == NULL) {
        ERROR("virtio-gpu: converting registered PCI device failed");
        return;
    }

    usched_mtx_lock(&g_lock);
    if (g_stage != VirtioGpuStageEmpty) {
        WARNING("virtio-gpu %u: ignoring extra device, device %u is already active",
                busDevice->Base.Id, g_device.DeviceId);
        __FreeBusDevice(busDevice);
    } else {
        __Start(busDevice);
    }
    usched_mtx_unlock(&g_lock);
}

void
ctt_driver_get_device_protocols_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId)
{
    bool serving;
    int  result;

    usched_mtx_lock(&g_lock);
    serving = (g_stage == VirtioGpuStageServing && g_device.DeviceId == deviceId);
    usched_mtx_unlock(&g_lock);
    if (!serving) {
        return;
    }

    result = ctt_driver_event_device_protocol_single(
        __crt_get_module_server(),
        message->client,
        deviceId,
        __PROTOCOL_NAME,
        SERVICE_CTT_DISPLAY_ID
    );
    if (result != 0) {
        ERROR("virtio-gpu %u: answering protocol query failed: %i", deviceId, result);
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
    if (result != 0) {
        WARNING("virtio-gpu: answering ioctl failed: %i", result);
    }
}
