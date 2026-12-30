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
 * Module entry points
 * - One device, the boot framebuffer that deviced registers. Its registration starts the
 *   module, in this order:
 *   1. Check the mode and map the framebuffer.
 *   2. Start the handle service of the sessions, as the first open needs it.
 *   3. Start the display service.
 *   4. Ask syslogd to stop drawing on the framebuffer. That comes last, as the log is
 *      not on the screen from then on until syslogd has its console image. When this
 *      step or the next one fails, syslogd may draw again.
 *   5. Announce the display protocol. syslogd and the other clients find the module by
 *      it, so nobody opens a session before.
 * - Locks: g_lock is the module lock. It guards g_device and display-common. The requests
 *   of the display contract, the worker and the cleanup job of the session handles take
 *   it. So does the start, which holds it while it waits for the answer of syslogd. The
 *   job that reads the answers never takes it. syslogd holds no lock while it calls this
 *   module, so the two never wait for each other.
 * - The worker (FbDisplayServiceStep) sleeps without a limit until a request wakes it.
 *   Only a list that waits for its time gives it a timer.
 */

#include <ctt_display_service.h>
#include <ctt_driver_service_server.h>
#include <ddk/convert/device.h>
#include <os/syslog.h>
#include <ddk/system/video.h>
#include <errno.h>
#include <gracht/link/vali.h>
#include <internal/_gracht.h>
#include <internal/_utils.h>
#include <ioset.h>
#include <os/services/lookup.h>
#include <os/usched/cond.h>
#include <os/usched/job.h>
#include <os/usched/usched.h>
#include <stdlib.h>
#include <sys_log_service_client.h>

#include "device.h"

extern gracht_server_t* __crt_get_module_server(void);

#define __PROTOCOL_NAME "display"

// How long a job sleeps before it tries again, in microseconds: one frame. The worker
// does so when it cannot read the clock, and the unload while a list waits.
#define __RETRY_SLEEP_US (USEC_PER_SEC / FB_DISPLAY_REFRESH_HZ)

// How often the unload tries to stop the display service. Each session can leave one
// list that waits for a frame, and the list after it.
#define __UNLOAD_STEPS (4U * DISPLAY_MAX_SESSIONS)

/**
 * Where the module is in its life.
 * Waiting: No device was registered.
 * Serving: The display is announced.
 * Stopped: The start failed, or the module unloads.
 */
enum __Stage {
    __StageWaiting,
    __StageServing,
    __StageStopped
};

/**
 * Whether syslogd may draw on the framebuffer.
 * Drawing: The module has not asked it to stop.
 * Asked: The module has asked, and syslogd may have stopped, also when no answer came.
 */
enum __SysLogState {
    __SysLogDrawing,
    __SysLogAsked
};

/**
 * What wakes the worker. Lock is only held to change WakeRequested, so a caller that
 * holds the module lock may take it.
 */
struct __WorkerSignal {
    struct usched_mtx Lock;
    struct usched_cnd Wakeup;
    bool              WakeRequested;
};

static struct FbDisplayDevice g_device;
static struct usched_mtx      g_lock;
static struct __WorkerSignal  g_signal;
static enum __Stage           g_stage = __StageWaiting;
static enum __SysLogState     g_sysLog = __SysLogDrawing;
static uuid_t                 g_worker = UUID_INVALID;
static uuid_t                 g_sessionCleanup = UUID_INVALID;

static void
__WakeWorker(void)
{
    usched_mtx_lock(&g_signal.Lock);
    g_signal.WakeRequested = true;
    usched_cnd_notify_one(&g_signal.Wakeup);
    usched_mtx_unlock(&g_signal.Lock);
}

/**
 * @brief Waits until something wakes the worker.
 * @param until The monotonic time (ns) at which the wait ends anyway, or NULL for none.
 */
static void
__WaitForWork(
    _In_ const uint64_t* until)
{
    struct timespec deadline = { 0 };

    if (until != NULL) {
        deadline.tv_sec = (time_t)(*until / NSEC_PER_SEC);
        deadline.tv_nsec = (long)(*until % NSEC_PER_SEC);
    }

    usched_mtx_lock(&g_signal.Lock);
    while (!g_signal.WakeRequested) {
        if (until == NULL) {
            usched_cnd_wait(&g_signal.Wakeup, &g_signal.Lock);
        } else if (usched_cnd_timedwait(&g_signal.Wakeup, &g_signal.Lock, &deadline) != 0) {
            break;
        }
    }
    g_signal.WakeRequested = false;
    usched_mtx_unlock(&g_signal.Lock);
}

static void
__SleepForRetry(void)
{
    if (usched_job_sleep_us(__RETRY_SLEEP_US) != 0) {
        WARNING_ONCE(fb_display_sleep, "fb-display: sleeping before the next try failed: %i", errno);
    }
}

static void
__WorkerJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    uint64_t until;
    uint64_t now;
    bool     timed = false;
    oserr_t  status;

    (void)argument;
    while (!usched_is_cancelled(cancellationToken)) {
        __WaitForWork(timed ? &until : NULL);

        // The clock is read with the lock held, as the wait for the lock can take as long
        // as a copy.
        usched_mtx_lock(&g_lock);
        status = FbDisplayReadClock(&now);
        if (status == OS_EOK) {
            FbDisplayServiceStep(&g_device, now);
            timed = FbDisplayServiceHasDeadline(&g_device, &until);
        }
        usched_mtx_unlock(&g_lock);

        // The work is still there, so the next try must not wait for another wake.
        if (status != OS_EOK) {
            WARNING_ONCE(fb_display_worker_clock, "fb-display: the worker cannot read the clock: %u", status);
            __SleepForRetry();
            __WakeWorker();
        }
    }
}

/**
 * @brief Asks syslogd to stop drawing on the framebuffer. The answer comes after a draw
 * that was running has ended.
 */
static oserr_t
__InhibitSysLog(void)
{
    struct vali_link_message message;
    uuid_t                   sysLog = OSServiceGetSysLog();
    oserr_t                  answer = OS_EOK;
    oserr_t                  status;

    if (sysLog == UUID_INVALID) {
        ERROR("fb-display: the syslog service is not available");
        return OS_ENOENT;
    }

    message = (struct vali_link_message)VALI_MSG_INIT_HANDLE(sysLog);
    if (sys_log_inhibit(GetGrachtClient(), &message.base) != 0) {
        ERROR("fb-display: sending inhibit to syslogd failed: errno %i", errno);
        return OS_EPROTOCOL;
    }

    // From here on syslogd may stop at any time, also when its answer gets lost.
    g_sysLog = __SysLogAsked;
    status = __GrachtAwaitCompleted(GetGrachtClient(), &message.base, GRACHT_AWAIT_ASYNC);
    if (status != OS_EOK) {
        ERROR("fb-display: waiting for the answer of syslogd to inhibit failed: %u", status);
        return status;
    }
    if (sys_log_inhibit_result(GetGrachtClient(), &message.base, &answer) != 0) {
        ERROR("fb-display: reading the answer of syslogd to inhibit failed: errno %i", errno);
        return OS_EPROTOCOL;
    }
    if (answer != OS_EOK) {
        ERROR("fb-display: syslogd refused inhibit: %u", answer);
    }
    return answer;
}

/**
 * @brief Lets syslogd draw on the framebuffer again, when this module had asked it to
 * stop. It changes nothing once syslogd has had a console image, as it never goes back to
 * the framebuffer then (protocols/syslog.gr).
 */
static void
__UninhibitSysLog(void)
{
    struct vali_link_message message;

    if (g_sysLog != __SysLogAsked) {
        return;
    }
    message = (struct vali_link_message)VALI_MSG_INIT_HANDLE(OSServiceGetSysLog());
    if (sys_log_uninhibit(GetGrachtClient(), &message.base) != 0) {
        ERROR("fb-display: sending uninhibit to syslogd failed: errno %i, the log is not on the screen", errno);
        return;
    }
    g_sysLog = __SysLogDrawing;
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
        ERROR("fb-display %u: announcing the display protocol failed: %i", g_device.DeviceId, result);
        return OS_EPROTOCOL;
    }
    return OS_EOK;
}

// Checks the mode and maps the framebuffer. There is no call to unmap it, so it stays
// mapped after a later failure.
static oserr_t
__MapFramebuffer(void)
{
    OSBootVideoDescriptor_t video;
    oserr_t                 status;

    status = BootVideoQuery(&video);
    if (status != OS_EOK) {
        ERROR("fb-display: reading the mode of the framebuffer failed: %u", status);
        return status;
    }
    status = FbDisplayFramebufferCheck(&video, &g_device.Framebuffer);
    if (status != OS_EOK) {
        return status;
    }
    g_device.Framebuffer.Address = BootVideoMapFramebuffer();
    if (g_device.Framebuffer.Address == NULL) {
        ERROR("fb-display: mapping the framebuffer failed");
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

// The steps of the start, see the top of the file. Called with g_lock held.
static oserr_t
__RunStartSteps(void)
{
    oserr_t status;

    status = FbDisplayReadClock(&g_device.StartedAt);
    if (status != OS_EOK) {
        ERROR("fb-display %u: reading the clock failed: %u", g_device.DeviceId, status);
        return status;
    }
    status = __MapFramebuffer();
    if (status != OS_EOK) {
        return status;
    }
    status = FbDisplaySessionHandlesStart(&g_device, &g_sessionCleanup);
    if (status != OS_EOK) {
        return status;
    }
    status = FbDisplayServiceStart(&g_device);
    if (status != OS_EOK) {
        return status;
    }
    status = __InhibitSysLog();
    if (status != OS_EOK) {
        return status;
    }
    return __AnnounceProtocol();
}

/**
 * @brief Starts the module. A start that fails gives the screen back to syslogd and stops
 * the display service. The cleanup job of the session handles needs g_lock to end, so the
 * unload waits for it. Called with g_lock held.
 */
static void
__Start(void)
{
    oserr_t status;
    oserr_t undoStatus;

    g_device.Server = __crt_get_module_server();
    g_device.Authenticate = DisplayAuthenticateVali;
    g_device.ModuleLock = &g_lock;
    g_device.WakeWorker = __WakeWorker;
    status = __RunStartSteps();
    if (status == OS_EOK) {
        g_stage = __StageServing;
        NOTICE("fb-display %u: serving the %ux%u framebuffer of the firmware (%s, %zu bytes for each row)",
               g_device.DeviceId, g_device.Framebuffer.Width, g_device.Framebuffer.Height,
               g_device.Framebuffer.Pixels == FbDisplayPixelsXrgb ? "red in bits 16 to 23" : "red in bits 0 to 7",
               g_device.Framebuffer.Stride);
        return;
    }

    ERROR("fb-display %u: the start failed: %u, the framebuffer stays with syslogd", g_device.DeviceId, status);
    g_stage = __StageStopped;
    __UninhibitSysLog();
    SessionHandleServiceStop(&g_device.SessionHandles);
    undoStatus = FbDisplayServiceStop(&g_device);
    if (undoStatus != OS_EOK) {
        ERROR("fb-display %u: stopping the display service failed: %u, the unload tries again",
              g_device.DeviceId, undoStatus);
    }
}

oserr_t
OnLoad(void)
{
    int result;

    usched_mtx_init(&g_lock, USCHED_MUTEX_PLAIN);
    usched_mtx_init(&g_signal.Lock, USCHED_MUTEX_PLAIN);
    usched_cnd_init(&g_signal.Wakeup);

    g_worker = usched_job_queue(__WorkerJob, NULL);
    if (g_worker == UUID_INVALID) {
        ERROR("fb-display: queueing the worker failed");
        return OS_EOOM;
    }

    // The device can be registered from here on, so everything above must be ready.
    result = gracht_server_register_protocol(__crt_get_module_server(), &ctt_driver_server_protocol);
    if (result != 0) {
        ERROR("fb-display: registering the driver protocol failed: %i", result);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

// Waits for the end of a job.
static oserr_t
__JoinJob(
    _InOut_ uuid_t*     job,
    _In_    const char* name)
{
    int exitCode;

    if (*job == UUID_INVALID) {
        return OS_EOK;
    }
    if (usched_job_join(*job, &exitCode) != 0) {
        ERROR("fb-display: joining the %s failed: %i", name, errno);
        return OS_EUNKNOWN;
    }
    *job = UUID_INVALID;
    return OS_EOK;
}

// Tries once to stop the display service. While a list waits for its frame, this does the
// step of the worker, which has ended.
static oserr_t
__TryStopService(void)
{
    uint64_t now;
    oserr_t  status;
    oserr_t  clockStatus;

    usched_mtx_lock(&g_lock);
    status = FbDisplayServiceStop(&g_device);
    if (status == OS_EBUSY) {
        clockStatus = FbDisplayReadClock(&now);
        if (clockStatus == OS_EOK) {
            FbDisplayServiceStep(&g_device, now);
        } else {
            WARNING_ONCE(fb_display_unload_clock, "fb-display: the unload cannot read the clock: %u", clockStatus);
        }
    }
    usched_mtx_unlock(&g_lock);
    return status;
}

/**
 * @brief Stops the display service. Its sessions end, which can leave lists that wait
 * for their frame, so it can take some tries.
 */
static void
__StopService(void)
{
    uint32_t step;

    for (step = 0; step < __UNLOAD_STEPS; step++) {
        if (__TryStopService() != OS_EBUSY) {
            return;
        }
        __SleepForRetry();
    }
    ERROR("fb-display %u: the display service stayed busy during the unload", g_device.DeviceId);
}

/**
 * The worker ends first, so only this function runs steps. The cleanup job of the session
 * handles calls display-common, so it ends before the display service does.
 */
void
OnUnload(void)
{
    // A start that runs now ends first, and no later one begins.
    usched_mtx_lock(&g_lock);
    g_stage = __StageStopped;
    SessionHandleServiceStop(&g_device.SessionHandles);
    usched_mtx_unlock(&g_lock);

    if (g_worker != UUID_INVALID && usched_job_cancel(g_worker) != 0) {
        ERROR("fb-display: cancelling the worker failed: %i", errno);
        return;
    }
    __WakeWorker();
    if (__JoinJob(&g_worker, "worker") != OS_EOK ||
        __JoinJob(&g_sessionCleanup, "cleanup job of the session handles") != OS_EOK) {
        return;
    }
    SessionHandleServiceClose(&g_device.SessionHandles);

    __StopService();
    __UninhibitSysLog();
}

oserr_t
OnEvent(
    _In_ struct ioset_event* event)
{
    // The module adds no descriptor of its own to the event set.
    (void)event;
    return OS_ENOENT;
}

oserr_t
OnDeviceRemove(
    _In_ uuid_t                  deviceId,
    _In_ enum DeviceRemoveReason reason)
{
    // The boot framebuffer is not removed while the system runs.
    (void)deviceId;
    (void)reason;
    return OS_ENOTSUPPORTED;
}

static void
__FreeDescription(
    _In_ Device_t* description)
{
    free(description->Identification.Description);
    free(description->Identification.Manufacturer);
    free(description->Identification.Product);
    free(description->Identification.Revision);
    free(description->Identification.Serial);
    free(description);
}

void
ctt_driver_register_device_invocation(
    _In_ struct gracht_message*   message,
    _In_ const struct sys_device* device)
{
    Device_t* description;
    uuid_t    deviceId;

    (void)message;

    // deviced has matched the vendor and the product. The framebuffer itself is described
    // by the kernel, so only the ID is needed.
    description = from_sys_device(device);
    if (description == NULL) {
        ERROR("fb-display: reading the description of the device failed");
        return;
    }
    deviceId = description->Id;
    __FreeDescription(description);

    usched_mtx_lock(&g_lock);
    if (g_stage != __StageWaiting) {
        WARNING("fb-display %u: ignored, there is one boot framebuffer and device %u is it",
                deviceId, g_device.DeviceId);
    } else {
        g_device.DeviceId = deviceId;
        __Start();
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
    serving = g_stage == __StageServing && g_device.DeviceId == deviceId;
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
        ERROR("fb-display %u: answering the protocol query failed: %i", deviceId, result);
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
        WARNING("fb-display: answering an ioctl failed: %i", result);
    }
}
