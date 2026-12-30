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
 * V3D module: the module entry points, the driver contract, the interrupt
 * event, the worker job and the locks. Every decision is in platform.c,
 * interrupt.c and service.c (see device.h).
 *
 * The module drives one GPU. Its life:
 * 1. OnLoad registers the driver contract and queues the worker job, which
 *    waits until it is woken.
 * 2. deviced hands over the device (register_device). The module picks the
 *    variant from the compatible string, creates the interrupt event, runs
 *    the start steps (V3dPlatformStart), and wakes the worker.
 * 3. The worker runs V3dDeviceStep when the fast handler signals and when
 *    the 10 ms timer step is due. Once the library reports Running, that step
 *    attaches the graphics service, and the worker announces the graphics
 *    protocol to deviced.
 * 4. OnUnload stops the worker, ends the cleanup job of the session handles,
 *    stops the service, undoes the start steps and closes the event.
 *
 * Jobs and locks:
 * The module runtime runs every Gracht request as its own usched job, calls
 * OnEvent from the job that reads the module's I/O set, and runs the worker
 * and the cleanup job of the session handles as two more jobs. The cleanup
 * job (modules/graphics/session-handle) waits for closed session handles
 * without a lock, and ends their sessions in the graphics core. The module
 * keeps the one execution unit a process starts with, so no two jobs run at
 * the same time, and a job runs until it waits.
 * The graphics core, the extension and the hardware library rely on this
 * rule:
 * - A graphics request never waits inside them. Their SHM and DMA calls and
 *   the syslog write are system calls that do not switch jobs.
 * - A send never waits and does not switch jobs. When the ring of its receiver
 *   is full, the runtime keeps the message. The code does not depend on this
 *   and keeps no state across a send: the request handlers answer after their
 *   last use of the core, and the late reply of a wait is sent after its
 *   place is free (librt/libddk/graphics/wait_replies.c). The worker sends
 *   those late replies with g_lock held.
 * - The worker waits inside the library in one place, the power cycle, while
 *   deviced answers. Request jobs run then, and the library allows that
 *   (testing/graphics/v3d_module_reset_test.c).
 * Raising the number of execution units breaks the rule. The Gracht requests
 * of the graphics protocols run in the graphics libraries, outside the locks
 * below. See "Serialization" in modules/graphics/v3d/README.md.
 *
 * Locks:
 * - g_lock guards g_device. Everything that enters platform.c, service.c,
 *   the graphics core, the extension or the hardware library from this file
 *   holds it: registration, the worker step, the protocol query, the end of
 *   a session by its handle, and unload. It is held across calls to deviced
 *   (the start steps and the power cycle).
 * - g_event guards the interrupt event and the wake-up of the worker.
 *   OnEvent takes only this lock. The job that reads the I/O set also
 *   receives deviced's replies, so it must never wait for g_lock, which may
 *   be held by a job that waits for such a reply. That is why OnEvent wakes
 *   the worker and does not enter the hardware library itself.
 */

#define __TRACE
#include <ctt_driver_service_server.h>
#include <ctt_graphics_service.h>
#include <ddk/convert/device.h>
#include <os/syslog.h>
#include <errno.h>
#include <event.h>
#include <io.h>
#include <ioctl.h>
#include <ioset.h>
#include <os/time.h>
#include <os/usched/cond.h>
#include <os/usched/job.h>
#include <os/usched/mutex.h>
#include <os/usched/usched.h>
#include <ddk/session-handle/service.h>
#include <stdlib.h>

#include "device.h"

extern gracht_server_t* __crt_get_module_server(void);

// Name of the protocol the module announces to deviced. The ID it announces
// is the service ID of the graphics contract, SERVICE_CTT_GRAPHICS_ID.
#define __PROTOCOL_NAME "graphics"

// How long unload waits for accepted jobs before the core can be destroyed:
// at most __UNLOAD_STEPS worker steps of one timer period each, 5 s in all.
#define __UNLOAD_STEPS 500U

/**
 * Where the interrupt event descriptor stands.
 */
enum __EventState {
    // No descriptor exists. Descriptor is -1.
    __EventClosed,
    // The descriptor exists and is not in the module's I/O set.
    __EventOpen,
    // The descriptor is in the I/O set, so OnEvent can be called for it.
    __EventInIoSet
};

/**
 * @brief The interrupt event and the wake-up of the worker, all under Lock.
 * Descriptor and State: the event the fast handler signals. WakeRequested:
 * set by OnEvent, registration and unload, cleared by the worker when it
 * wakes. Wakeup: the condition the worker waits on.
 */
struct __Event {
    struct usched_mtx Lock;
    struct usched_cnd Wakeup;
    int               Descriptor;
    enum __EventState State;
    bool              WakeRequested;
};

static struct V3dDevice  g_device = { .EventDescriptor = -1 };
static struct usched_mtx g_lock;
static struct __Event    g_event = { .Descriptor = -1 };
static uuid_t            g_worker = UUID_INVALID;

static void
__FreeDescription(
    _In_ Device_t* description)
{
    // from_sys_device copies every identification string.
    free(description->Identification.Description);
    free(description->Identification.Manufacturer);
    free(description->Identification.Product);
    free(description->Identification.Revision);
    free(description->Identification.Serial);
    free(description);
}

static oserr_t
__Now(
    _Out_ uint64_t* nowOut)
{
    OSTimestamp_t time;
    oserr_t       status;

    // The graphics libraries count in nanoseconds on the monotonic clock.
    status = OSGetTime(OSTimeSource_MONOTONIC, &time);
    if (status != OS_EOK) {
        return status;
    }
    *nowOut = (uint64_t)time.Seconds * NSEC_PER_SEC + (uint64_t)time.Nanoseconds;
    return OS_EOK;
}

/////////////////////////////////////////////////////////////////////////////
// The interrupt event and the worker wake-up.

static void
__WakeWorker(void)
{
    usched_mtx_lock(&g_event.Lock);
    g_event.WakeRequested = true;
    usched_cnd_notify_one(&g_event.Wakeup);
    usched_mtx_unlock(&g_event.Lock);
}

static oserr_t
__OpenEvent(
    _In_  uuid_t deviceId,
    _Out_ int*   descriptorOut)
{
    int descriptor;
    int nonBlocking = 1;
    int result;

    descriptor = eventd(0, EVT_RESET_EVENT);
    if (descriptor < 0) {
        ERROR("V3D %u: creating the interrupt event failed: %i", deviceId, errno);
        return OS_EUNKNOWN;
    }
    usched_mtx_lock(&g_event.Lock);
    g_event.Descriptor = descriptor;
    g_event.State = __EventOpen;
    usched_mtx_unlock(&g_event.Lock);

    // OnEvent takes the counter, and it must never wait for a signal there.
    result = ioctl(descriptor, FIONBIO, &nonBlocking);
    if (result) {
        ERROR("V3D %u: making the interrupt event non-blocking failed: %i", deviceId, result);
        return OS_EUNKNOWN;
    }

    // OnEvent matches on the state, so it is set before the descriptor joins
    // the I/O set. The first event then always finds it.
    usched_mtx_lock(&g_event.Lock);
    g_event.State = __EventInIoSet;
    usched_mtx_unlock(&g_event.Lock);
    result = ioset_ctrl(
        gracht_server_get_aio_handle(__crt_get_module_server()),
        IOSET_ADD,
        descriptor,
        &(struct ioset_event) {
            .data.iod = descriptor,
            .events = IOSETSYN
        }
    );
    if (result) {
        ERROR("V3D %u: adding the interrupt event to the I/O set failed: %i", deviceId, result);
        usched_mtx_lock(&g_event.Lock);
        g_event.State = __EventOpen;
        usched_mtx_unlock(&g_event.Lock);
        return OS_EUNKNOWN;
    }
    *descriptorOut = descriptor;
    return OS_EOK;
}

static void
__CloseEvent(
    _In_ uuid_t deviceId)
{
    enum __EventState state;
    int               descriptor;
    int               result;

    // Only after every interrupt line is destroyed: a running fast handler
    // may still signal the event until then. The descriptor leaves the I/O
    // set first, so OnEvent never reads a closed descriptor number.
    usched_mtx_lock(&g_event.Lock);
    state = g_event.State;
    descriptor = g_event.Descriptor;
    g_event.State = __EventClosed;
    g_event.Descriptor = -1;
    usched_mtx_unlock(&g_event.Lock);

    if (state == __EventInIoSet) {
        result = ioset_ctrl(
            gracht_server_get_aio_handle(__crt_get_module_server()),
            IOSET_DEL,
            descriptor,
            &(struct ioset_event) {
                .data.iod = descriptor,
                .events = IOSETSYN
            }
        );
        if (result) {
            WARNING("V3D %u: removing the interrupt event from the I/O set failed: %i", deviceId, result);
        }
    }
    if (state != __EventClosed) {
        result = close(descriptor);
        if (result) {
            WARNING("V3D %u: closing the interrupt event failed: %i", deviceId, result);
        }
    }
}

static void
__TakeEventCounter(void)
{
    unsigned int signal;
    int          raised = 0;

    // g_event.Lock must be held. The counter is 0 or 1. A fast handler on
    // another core can raise it just before this read and mark the I/O set
    // just after it, so a later event may find the counter at 0. That is
    // normal, so the counter is checked first and read only when it is
    // raised. The descriptor is non-blocking. libc does not set errno when
    // this read fails, so errno is cleared first.
    if (ioctl(g_event.Descriptor, FIONREAD, &raised)) {
        WARNING("V3D: querying the interrupt event failed: %i", errno);
        return;
    }
    if (raised <= 0) {
        return;
    }
    errno = 0;
    if (read(g_event.Descriptor, &signal, sizeof(signal)) != sizeof(signal)) {
        WARNING("V3D: taking the raised interrupt event failed: %i", errno);
    }
}

/////////////////////////////////////////////////////////////////////////////
// The worker job.

static void
__WaitForWork(
    _In_ bool     timed,
    _In_ uint64_t untilNs)
{
    struct timespec until;

    // The timer is kept on the monotonic clock, which is also the clock of
    // the condition wait, so the timer is the deadline. A deadline that has
    // passed ends the wait at once.
    if (timed) {
        until.tv_sec = (time_t)(untilNs / NSEC_PER_SEC);
        until.tv_nsec = (long)(untilNs % NSEC_PER_SEC);
    }

    // The condition can return without a signal, so the request is checked
    // again after each return. A timeout ends the wait.
    usched_mtx_lock(&g_event.Lock);
    while (!g_event.WakeRequested) {
        if (!timed) {
            usched_cnd_wait(&g_event.Wakeup, &g_event.Lock);
        } else if (usched_cnd_timedwait(&g_event.Wakeup, &g_event.Lock, &until) != 0) {
            break;
        }
    }
    g_event.WakeRequested = false;
    usched_mtx_unlock(&g_event.Lock);
}

static void
__AnnounceProtocol(
    _In_ uuid_t deviceId)
{
    int result;

    // deviced subscribes to the driver contract of every driver it starts,
    // so the event reaches it. It asked for the protocols right after the
    // registration, while the GPU was still coming up, and got no answer
    // then. A protocol it already knows is ignored.
    result = ctt_driver_event_device_protocol_all(
        __crt_get_module_server(),
        deviceId,
        __PROTOCOL_NAME,
        SERVICE_CTT_GRAPHICS_ID
    );
    if (result) {
        ERROR("V3D %u: announcing the graphics protocol to deviced failed: %i", deviceId, result);
    }
}

static void
__WorkerJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    enum V3dDeviceStage before;
    enum V3dDeviceStage after;
    uint64_t            nextTimer = 0;
    uint64_t            now;
    bool                active = false;
    uuid_t              deviceId = UUID_INVALID;

    (void)argument;

    // The worker waits until the timer step is due or it is woken. It sleeps
    // without a time limit while there is no GPU to drive.
    while (!usched_is_cancelled(cancellationToken)) {
        __WaitForWork(active, nextTimer);

        // Without a clock no deadline can be checked. The worker then waits
        // one timer period, so it does not spin, and tries again.
        if (__Now(&now) != OS_EOK) {
            WARNING_ONCE(v3d_step_clock, "V3D: the worker could not read the monotonic clock");
            if (usched_job_sleep_us(V3D_TIMER_PERIOD_NS / NSEC_PER_USEC) != 0) {
                WARNING_ONCE(v3d_step_sleep, "V3D: the worker could not sleep: %i", errno);
            }
            continue;
        }

        usched_mtx_lock(&g_lock);
        before = g_device.Stage;
        V3dDeviceStep(&g_device, now);
        after = g_device.Stage;
        nextTimer = g_device.NextTimer;
        active = after == V3dDeviceBringingUp || after == V3dDeviceServing;
        if (g_device.Platform != NULL) {
            deviceId = g_device.Platform->Base.Id;
        }
        usched_mtx_unlock(&g_lock);

        if (before == V3dDeviceBringingUp && after == V3dDeviceServing) {
            __AnnounceProtocol(deviceId);
        }
    }
}

/////////////////////////////////////////////////////////////////////////////
// Registration.

static PlatformDevice_t*
__ConvertDescription(
    _In_ const struct sys_device* description)
{
    Device_t* base;

    // deviced publishes the V3D node as a platform device.
    if (description->content_type != SYS_DEVICE_CONTENT_PLATFORM) {
        ERROR("V3D: device of content type %u is not a platform device", (unsigned int)description->content_type);
        return NULL;
    }
    base = from_sys_device(description);
    if (base == NULL) {
        ERROR("V3D: converting the registered device failed");
        return NULL;
    }
    if (base->Length != sizeof(PlatformDevice_t) || !PlatformDeviceValidate((PlatformDevice_t*)base)) {
        ERROR("V3D %u: the registered device is not a valid platform device", base->Id);
        __FreeDescription(base);
        return NULL;
    }
    return (PlatformDevice_t*)base;
}

static void
__RegisterDevice(
    _In_ const struct sys_device* description)
{
    PlatformDevice_t* platform;
    uint64_t          now;
    oserr_t           status;

    // g_lock must be held.
    if (g_device.Stage != V3dDeviceAbsent) {
        WARNING("V3D: a second device was registered, the module drives one GPU only");
        return;
    }
    platform = __ConvertDescription(description);
    if (platform == NULL) {
        return;
    }
    NOTICE("V3D %u: registered platform device \"%s\", firmware node %u", platform->Base.Id,
        platform->Compatibles, platform->FirmwareNode);

    // From here on the device record keeps the description until unload,
    // also when the start fails.
    g_device.Platform = platform;
    g_device.Stage = V3dDeviceStopped;
    g_device.Server = __crt_get_module_server();
    g_device.Authenticate = GraphicsAuthenticateVali;
    g_device.Variant = V3dPlatformFindVariant(platform);
    if (g_device.Variant == NULL) {
        return;
    }

    status = __Now(&now);
    if (status != OS_EOK) {
        ERROR("V3D %u: reading the monotonic clock failed: %u", platform->Base.Id, status);
        return;
    }

    // The interrupt lines are given the event during the start steps, so it
    // exists first. A half made event is closed again at once.
    status = __OpenEvent(platform->Base.Id, &g_device.EventDescriptor);
    if (status != OS_EOK) {
        __CloseEvent(platform->Base.Id);
        return;
    }

    // V3dPlatformStart logs a failure and undoes the steps before it. When
    // an undo step failed too, an interrupt line may still signal the event,
    // so it stays until unload.
    status = V3dPlatformStart(&g_device, now);
    if (status != OS_EOK) {
        if (g_device.StartStep == V3dStartNone) {
            __CloseEvent(platform->Base.Id);
            g_device.EventDescriptor = -1;
        }
        return;
    }

    // The worker takes over from here. On V3D 4.2 bring-up is usually done
    // already, and its first step attaches the service.
    g_device.Stage = V3dDeviceBringingUp;
    __WakeWorker();
}

/////////////////////////////////////////////////////////////////////////////
// Module entry points and IPC handlers.

oserr_t
OnLoad(void)
{
    int result;

    usched_mtx_init(&g_lock, USCHED_MUTEX_PLAIN);
    usched_mtx_init(&g_event.Lock, USCHED_MUTEX_PLAIN);
    usched_cnd_init(&g_event.Wakeup);
    g_device.ModuleLock = &g_lock;

    // deviced uses the driver contract to hand over the device. The graphics
    // protocols are attached once the GPU is up (service.c).
    result = gracht_server_register_protocol(__crt_get_module_server(), &ctt_driver_server_protocol);
    if (result) {
        ERROR("V3D: registering the driver protocol failed: %i", result);
        return OS_EUNKNOWN;
    }

    g_worker = usched_job_queue(__WorkerJob, NULL);
    if (g_worker == UUID_INVALID) {
        ERROR("V3D: queueing the worker job failed");
        return OS_EOOM;
    }
    return OS_EOK;
}

static void
__StopService(void)
{
    uint64_t now;
    uint32_t step;
    oserr_t  status;

    // g_lock must be held, and the worker job has ended. Destroying the core
    // answers OS_EBUSY while accepted jobs have not ended. The device then
    // moves on by one worker step and the destroy is tried again.
    for (step = 0; step < __UNLOAD_STEPS; step++) {
        status = V3dServiceStop(&g_device);
        if (status != OS_EBUSY) {
            return;
        }
        if (usched_job_sleep_us(V3D_TIMER_PERIOD_NS / NSEC_PER_USEC) != 0) {
            WARNING_ONCE(v3d_unload_sleep, "V3D: unload could not sleep between steps: %i", errno);
        }
        if (__Now(&now) != OS_EOK) {
            WARNING_ONCE(v3d_unload_clock, "V3D: unload could not read the monotonic clock");
            continue;
        }
        V3dDeviceStep(&g_device, now);
    }
    ERROR("V3D: accepted jobs did not end within %u steps, the service is kept", __UNLOAD_STEPS);
}

void
OnUnload(void)
{
    oserr_t status;
    uuid_t  deviceId;
    int     exitCode;

    // The worker is stopped first and without g_lock, because it takes
    // g_lock on every step. The wake-up ends its wait.
    if (g_worker != UUID_INVALID) {
        if (usched_job_cancel(g_worker) != 0) {
            ERROR("V3D: cancelling the worker job failed: %i", errno);
            return;
        }
        __WakeWorker();

        // The exit code is not used. A place for it is still passed, because
        // older versions of usched_job_join always stored it.
        if (usched_job_join(g_worker, &exitCode) != 0) {
            ERROR("V3D: waiting for the worker job to end failed: %i", errno);
            return;
        }
        g_worker = UUID_INVALID;
    }

    // The cleanup job of the session handles calls the graphics core and
    // reads the registration, so it ends first, then the registration goes,
    // and only then does the service stop (the top of
    // modules/graphics/session-handle/service.c). The job takes g_lock, so
    // the join runs without it.
    if (g_device.CleanupJob != UUID_INVALID) {
        usched_mtx_lock(&g_lock);
        SessionHandleServiceStop(&g_device.SessionHandles);
        usched_mtx_unlock(&g_lock);
        if (usched_job_join(g_device.CleanupJob, &exitCode) != 0) {
            ERROR("V3D: waiting for the cleanup job of the session handles to end failed: %i", errno);
            return;
        }
        g_device.CleanupJob = UUID_INVALID;
    }
    SessionHandleServiceClose(&g_device.SessionHandles);

    usched_mtx_lock(&g_lock);
    if (g_device.Platform == NULL) {
        usched_mtx_unlock(&g_lock);
        return;
    }
    deviceId = g_device.Platform->Base.Id;

    // Teardown runs the start in reverse: the service, then the platform
    // steps, then the event. A step that does not finish keeps what it
    // holds, because the GPU may still use that memory.
    __StopService();
    if (g_device.ServiceStep == V3dServiceNone) {
        status = V3dPlatformStop(&g_device);
        if (status != OS_EOK) {
            ERROR("V3D %u: releasing the device at unload failed: %u", deviceId, status);
        }
    }
    if (g_device.StartStep == V3dStartNone) {
        __CloseEvent(deviceId);
        g_device.EventDescriptor = -1;
        __FreeDescription(&g_device.Platform->Base);
        g_device.Platform = NULL;
    }
    g_device.Stage = V3dDeviceStopped;
    usched_mtx_unlock(&g_lock);
}

oserr_t
OnEvent(
    _In_ struct ioset_event* event)
{
    if (event == NULL || !(event->events & IOSETSYN)) {
        return OS_ENOENT;
    }

    // Every other event belongs to the IPC server, which would treat the
    // interrupt event as an IPC link, so ours must never reach it. The work
    // runs on the worker (see the top of this file).
    usched_mtx_lock(&g_event.Lock);
    if (g_event.State != __EventInIoSet || event->data.iod != g_event.Descriptor) {
        usched_mtx_unlock(&g_event.Lock);
        return OS_ENOENT;
    }
    __TakeEventCounter();
    g_event.WakeRequested = true;
    usched_cnd_notify_one(&g_event.Wakeup);
    usched_mtx_unlock(&g_event.Lock);
    return OS_EOK;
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
    bool serving;
    int  result;

    // deviced asks right after the registration, usually before the GPU is
    // up. The worker announces the protocol once it is (__AnnounceProtocol).
    usched_mtx_lock(&g_lock);
    serving = g_device.Stage == V3dDeviceServing && g_device.Platform->Base.Id == deviceId;
    usched_mtx_unlock(&g_lock);
    if (!serving) {
        return;
    }

    result = ctt_driver_event_device_protocol_single(
        __crt_get_module_server(),
        message->client,
        deviceId,
        __PROTOCOL_NAME,
        SERVICE_CTT_GRAPHICS_ID
    );
    if (result) {
        ERROR("V3D %u: answering the protocol query failed: %i", deviceId, result);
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
        WARNING("V3D: answering a driver ioctl failed: %i", result);
    }
}
