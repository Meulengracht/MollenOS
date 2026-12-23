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
 * bcm-display module: entry points, driver contract handlers, interrupt event
 * descriptor, worker job, detection job, setup job, render wait job and locks.
 * Follows the single-execution-unit locking model documented in
 * modules/graphics/v3d/module/main.c.
 *
 * The requests of the display contract run as jobs of their own, one for each
 * request. Each takes g_lock before it reaches display-common
 * (DisplayRequestBegin in modules/graphics/display-common/protocol.c).
 *
 * The worker runs BcmDisplayServiceStep when it is woken (frame interrupt,
 * a new list, a held present, the render wait job) and every
 * BCM_DISPLAY_POLL_FRAMES while the scaler has not taken a list. It also
 * polls a present that waits for rendering, but only after the render wait
 * job failed.
 *
 * The render wait job (render_wait.c) waits on the progress record of a held
 * present with an asynchronous futex wait and wakes the worker when the
 * record changes or the present's deadline passes. It takes g_lock only to
 * read the held present, never while it waits. The unload stops it, which
 * wakes the futex word it waits on, and joins it before the setup job ends
 * and before the display service stops, as the job reads the service.
 *
 * The detection job starts when the platform is up. It looks for a monitor and
 * reads its EDID (detect.c), which waits for the I2C driver, so it runs without
 * g_lock and apart from the jobs that handle requests. Then it takes g_lock and
 * starts the display service, whatever the detection found.
 * From then on the job looks for a change of the monitor, one round at a time
 * (BcmDisplayHotplugRound). It sleeps until a hot plug interrupt signals its event.
 * It also wakes for the second read of an EDID after a failure, that of the first look
 * included, so the display service never waits for a second read. When a hot plug line
 * is missing it polls (BcmDisplayHotplugNeedsPoll). It holds g_lock for the register
 * read and to keep and report a change, never while it reads the EDID.
 * The unload cancels the job, wakes it and joins it first. A job that sleeps ends at
 * once. The join can take as long as one wait for the I2C driver, 12 seconds, while the
 * job reads an EDID.
 *
 * The setup job (render.c) sets up the render sources of display images. It
 * calls deviced and the graphics service, and waits for their answers
 * without g_lock. It takes g_lock only to report a result to display-common.
 * The protocol_device events of deviced arrive on the job that reads the
 * module's I/O set, so their handler takes only the setup job's own lock,
 * never g_lock, which a job that waits for a reply may hold.
 *
 * The cleanup job of the session handles (session_handle.c and
 * modules/graphics/session-handle) starts with the display service and waits
 * on its queue without g_lock. For the IDs of closed session handles it takes
 * g_lock and ends their sessions in display-common. The unload stops it,
 * joins it and destroys its registration before the display service stops,
 * as modules/graphics/session-handle/service.c describes.
 */

#define __TRACE
#include <ctt_display_service.h>
#include <ctt_driver_service_server.h>
#include <ddk/convert.h>
#include <ddk/utils.h>
#include <errno.h>
#include <event.h>
#include <internal/_utils.h>
#include <io.h>
#include <ioctl.h>
#include <ioset.h>
#include <os/time.h>
#include <os/usched/cond.h>
#include <os/usched/job.h>
#include <os/usched/mutex.h>
#include <os/usched/usched.h>
#include <stdlib.h>
#include <sys_device_service_client.h>

#include "device.h"

extern gracht_server_t* __crt_get_module_server(void);

#define __PROTOCOL_NAME "display"
#define __UNLOAD_STEPS  100U

enum __EventState {
    __EventClosed = 0,
    __EventOpen,
    __EventInIoSet
};

// An event descriptor that a fast handler signals, and the job that OnEvent wakes
// for it. Name is used in the log.
struct __Event {
    const char*       Name;
    struct usched_mtx Lock;
    struct usched_cnd Wakeup;
    int               Descriptor;
    enum __EventState State;
    bool              WakeRequested;
};

static struct BcmDisplayDevice g_device = {
    .EventDescriptor = -1,
    .Hotplug.Descriptor = -1,
    .Output = {
        .ActiveSlotIdx = -1,
        .PendingSlotIdx = -1
    }
};

// The monotonic time (ns) at which the start of the platform began. The display
// service takes it as the generation of the device.
static uint64_t          g_startedAt;

// The module lock. It guards g_device, display-common and the hardware layer.
//
// A usched mutex blocks only the job that waits for it, so a job may hold it
// while it sleeps. These jobs take it, and none of them is the job that reads the
// module's I/O set. That job receives the replies of deviced, which a holder can
// wait for, so it must never wait for this lock. OnEvent and __OnProtocolDevice,
// which run on it, take only locks that are never held during a wait.
// - A request of the display contract. It sleeps in a change of the mode and when
//   it turns the output off, and it waits for deviced in the clock requests and the
//   HDMI reset of a start.
// - The worker job and the cleanup job of the session handles. They sleep when they
//   turn off the output of a session that ended.
// - A request of the driver contract. The last registered node starts the platform,
//   which waits for deviced and syslogd.
// - The setup job, the render wait job and the detection job. They hold it for short
//   steps, and the detection job for the start of the display service. When the monitor
//   changed, the detection job sends the event to the clients with the lock held, as
//   display-common does with its events.
// - The unload. It sleeps between its tries to stop the display service.
//
// A mode switch holds the lock from the stop of the old mode to the end of the start.
// It waits at most one frame of the old mode and about 25 ms when every block answers
// at once. When they do not, the limits are: the pixel valve stop (three frames, 125 ms
// at 24 Hz), four waits for the packet slots (100 ms each), HDMI active (1 s), the FIFO
// (2 ms), and the answers of deviced to three clock requests and, on the BCM2712, a
// reset (about 1 s each). A start that fails stops the output once more.
//
// Behind the switch wait: every other display request, also those of clients without
// control, the worker's look at the frame counter and at held presents, the end of a
// session whose client is gone, the report of a render source, a question for the
// module's protocols, and the unload. Each finds the output either on in one mode or
// off when it gets the lock.
static struct usched_mtx g_lock;

// g_event wakes the worker, for frame interrupts and for the module's own requests.
// g_hotplugEvent wakes the detection job, for the hot plug lines and for the unload.
static struct __Event    g_event = { .Name = "frame interrupt", .Descriptor = -1 };
static struct __Event    g_hotplugEvent = { .Name = "hot plug", .Descriptor = -1 };
static uuid_t            g_worker = UUID_INVALID;
static uuid_t            g_detect = UUID_INVALID;
static uuid_t            g_setup = UUID_INVALID;
static uuid_t            g_renderWait = UUID_INVALID;
static uuid_t            g_sessionCleanup = UUID_INVALID;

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

static oserr_t
__Now(
    _Out_ uint64_t* nowOut)
{
    OSTimestamp_t time;
    oserr_t       status;

    status = OSGetTime(OSTimeSource_MONOTONIC, &time);
    if (status != OS_EOK) {
        return status;
    }
    *nowOut = (uint64_t)time.Seconds * NSEC_PER_SEC + (uint64_t)time.Nanoseconds;
    return OS_EOK;
}

static void
__Wake(
    _In_ struct __Event* event)
{
    usched_mtx_lock(&event->Lock);
    event->WakeRequested = true;
    usched_cnd_notify_one(&event->Wakeup);
    usched_mtx_unlock(&event->Lock);
}

static void
__WakeWorker(void)
{
    __Wake(&g_event);
}

static oserr_t
__OpenEvent(
    _In_  struct __Event* event,
    _Out_ int*            descriptorOut)
{
    int descriptor;
    int nonBlocking = 1;
    int result;

    descriptor = eventd(0, EVT_RESET_EVENT);
    if (descriptor < 0) {
        ERROR("bcm-display: creating %s event failed: %i", event->Name, errno);
        return OS_EUNKNOWN;
    }
    usched_mtx_lock(&event->Lock);
    event->Descriptor = descriptor;
    event->State = __EventOpen;
    usched_mtx_unlock(&event->Lock);

    result = ioctl(descriptor, FIONBIO, &nonBlocking);
    if (result != 0) {
        ERROR("bcm-display: making %s event non-blocking failed: %i", event->Name, result);
        return OS_EUNKNOWN;
    }

    usched_mtx_lock(&event->Lock);
    event->State = __EventInIoSet;
    usched_mtx_unlock(&event->Lock);

    result = ioset_ctrl(
        gracht_server_get_aio_handle(__crt_get_module_server()),
        IOSET_ADD,
        descriptor,
        &(struct ioset_event) {
            .data.iod = descriptor,
            .events = IOSETSYN
        }
    );
    if (result != 0) {
        ERROR("bcm-display: adding %s event to I/O set failed: %i", event->Name, result);
        usched_mtx_lock(&event->Lock);
        event->State = __EventOpen;
        usched_mtx_unlock(&event->Lock);
        return OS_EUNKNOWN;
    }
    *descriptorOut = descriptor;
    return OS_EOK;
}

static void
__CloseEvent(
    _In_ struct __Event* event)
{
    enum __EventState state;
    int               descriptor;
    int               result;

    usched_mtx_lock(&event->Lock);
    state = event->State;
    descriptor = event->Descriptor;
    event->State = __EventClosed;
    event->Descriptor = -1;
    usched_mtx_unlock(&event->Lock);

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
        if (result != 0) {
            WARNING("bcm-display: removing %s event from I/O set failed: %i", event->Name, result);
        }
    }
    if (state != __EventClosed) {
        result = close(descriptor);
        if (result != 0) {
            WARNING("bcm-display: closing %s event failed: %i", event->Name, result);
        }
    }
}

// Closes both events. No interrupt line may use one any more.
static void
__CloseEvents(void)
{
    __CloseEvent(&g_event);
    g_device.EventDescriptor = -1;
    __CloseEvent(&g_hotplugEvent);
    g_device.Hotplug.Descriptor = -1;
}

static void
__TakeEventCounter(
    _In_ struct __Event* event)
{
    unsigned int signal;
    int          raised = 0;

    if (ioctl(event->Descriptor, FIONREAD, &raised) != 0) {
        WARNING("bcm-display: querying %s event failed: %i", event->Name, errno);
        return;
    }
    if (raised <= 0) {
        return;
    }
    errno = 0;
    if (read(event->Descriptor, &signal, sizeof(signal)) != sizeof(signal)) {
        WARNING("bcm-display: reading %s event failed: %i", event->Name, errno);
    }
}

static void
__WaitForWork(
    _In_ struct __Event* event,
    _In_ bool            timed,
    _In_ uint64_t        untilNs)
{
    struct timespec until;

    if (timed) {
        until.tv_sec = (time_t)(untilNs / NSEC_PER_SEC);
        until.tv_nsec = (long)(untilNs % NSEC_PER_SEC);
    }

    usched_mtx_lock(&event->Lock);
    while (!event->WakeRequested) {
        if (!timed) {
            usched_cnd_wait(&event->Wakeup, &event->Lock);
        } else if (usched_cnd_timedwait(&event->Wakeup, &event->Lock, &until) != 0) {
            break;
        }
    }
    event->WakeRequested = false;
    usched_mtx_unlock(&event->Lock);
}

static void
__AnnounceProtocol(
    _In_ uuid_t deviceId)
{
    int result;

    result = ctt_driver_event_device_protocol_all(
        __crt_get_module_server(),
        deviceId,
        __PROTOCOL_NAME,
        SERVICE_CTT_DISPLAY_ID
    );
    if (result != 0) {
        ERROR("bcm-display %u: announcing display protocol failed: %i", deviceId, result);
    }
}

static void
__WorkerJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    uint64_t nextPoll = 0;
    uint64_t now;
    bool     timed = false;

    (void)argument;
    while (!usched_is_cancelled(cancellationToken)) {
        __WaitForWork(&g_event, timed, nextPoll);

        // The clock is read with the lock held. The wait for the lock can take as
        // long as a mode switch, and with a time from before the switch the step
        // would report the new list as not taken much too early.
        usched_mtx_lock(&g_lock);
        if (__Now(&now) != OS_EOK) {
            usched_mtx_unlock(&g_lock);
            WARNING_ONCE(bcm_display_worker_clock, "bcm-display: worker failed to read monotonic clock");
            if (usched_job_sleep_us(BCM_DISPLAY_RETRY_SLEEP_NS / NSEC_PER_USEC) != 0) {
                WARNING_ONCE(bcm_display_worker_sleep, "bcm-display: worker failed to sleep: %i", errno);
            }
            continue;
        }
        if (g_device.Stage == BcmDisplayDeviceServing) {
            BcmDisplayServiceStep(&g_device, now);
            timed = BcmDisplayServiceNeedsPoll(&g_device);
            nextPoll = now + BcmDisplayServiceFramesNs(&g_device, BCM_DISPLAY_POLL_FRAMES);
        } else {
            timed = false;
        }
        usched_mtx_unlock(&g_lock);
    }
}

static PlatformDevice_t*
__ConvertDescription(
    _In_ const struct sys_device* description)
{
    Device_t* base;

    if (description->content_type != SYS_DEVICE_CONTENT_PLATFORM) {
        ERROR("bcm-display: device content type %u is not a platform device",
              (unsigned int)description->content_type);
        return NULL;
    }
    base = from_sys_device(description);
    if (base == NULL) {
        ERROR("bcm-display: converting registered device failed");
        return NULL;
    }
    if (base->Length != sizeof(PlatformDevice_t) || !PlatformDeviceValidate((PlatformDevice_t*)base)) {
        ERROR("bcm-display %u: invalid platform device description", base->Id);
        __FreeDescription(base);
        return NULL;
    }
    return (PlatformDevice_t*)base;
}

static bool
__AllNodesPresent(void)
{
    for (uint32_t i = 0; i < BcmDisplayNodeCount; i++) {
        if (g_device.Nodes[i] == NULL) {
            return false;
        }
    }
    return true;
}

/**
 * @brief Undoes the platform start after the handle service or the display
 * service failed to start, and stops the device. A display service that was
 * created and could not be destroyed keeps the platform, and the unload
 * tries again.
 */
static void
__UndoPlatformStart(void)
{
    oserr_t status;

    if (g_device.ServiceStep == BcmDisplayServiceNone) {
        status = BcmDisplayPlatformStop(&g_device);
        if (status != OS_EOK) {
            ERROR("bcm-display: stopping platform after service failure failed: %u", status);
        }
        if (g_device.StartStep == BcmDisplayStartNone) {
            __CloseEvents();
        }
    }
    g_device.Stage = BcmDisplayDeviceStopped;
}

// Starts the display service on the started platform. Called with g_lock held.
static void
__StartService(void)
{
    uuid_t  hvsId;
    oserr_t status;

    // The handle service comes first: the first open needs its registration.
    status = BcmDisplaySessionHandlesStart(&g_device, &g_sessionCleanup);
    if (status != OS_EOK) {
        __UndoPlatformStart();
        return;
    }

    status = BcmDisplayServiceStart(&g_device, g_startedAt);
    if (status != OS_EOK) {
        // The job ends when it runs next. It needs g_lock to see the stop,
        // so the unload joins it and closes the registration.
        SessionHandleServiceStop(&g_device.SessionHandles);
        __UndoPlatformStart();
        return;
    }

    g_device.Stage = BcmDisplayDeviceServing;
    hvsId = g_device.Nodes[BcmDisplayNodeHvs]->Base.Id;
    NOTICE("bcm-display %u: %s HDMI0 display service ready",
           hvsId, g_device.SoC == BcmDisplaySoCBcm2711 ? "BCM2711" : "BCM2712");
    __AnnounceProtocol(hvsId);
}

// Sleeps until the detection job must look at the monitor again, and runs that round.
// A wake of the unload ends it without a round.
static void
__RunNextHotplugRound(
    _In_ const void* cancellationToken)
{
    const struct BcmDisplayHotplugWatch* watch = &g_device.Hotplug;
    bool                                 timed = BcmDisplayHotplugNeedsPoll(&g_device);
    uint64_t                             nextRound = watch->LastRoundAt + BCM_DISPLAY_HOTPLUG_POLL_NS;
    uint64_t                             now;

    // The second read of an EDID has its own time, also when the job polls.
    if (watch->SecondRead == BcmDisplaySecondReadWaiting) {
        timed = true;
        nextRound = watch->SecondReadAt;
    }
    __WaitForWork(&g_hotplugEvent, timed, nextRound);
    if (usched_is_cancelled(cancellationToken)) {
        return;
    }
    if (__Now(&now) != OS_EOK) {
        WARNING_ONCE(bcm_display_hotplug_clock, "bcm-display: hot plug round failed to read monotonic clock");
        if (usched_job_sleep_us(BCM_DISPLAY_RETRY_SLEEP_NS / NSEC_PER_USEC) != 0) {
            WARNING_ONCE(bcm_display_hotplug_sleep, "bcm-display: hot plug round failed to sleep: %i", errno);
        }

        // The wake may have been an interrupt, so the next try must not wait.
        __Wake(&g_hotplugEvent);
        return;
    }

    BcmDisplayHotplugRound(&g_device, cancellationToken, now);
}

// Looks for a monitor, starts the display service, and then looks for a change of the
// monitor until the unload. The start does not depend on what was found, as there is
// a list of modes for every case.
static void
__DetectionJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    enum BcmDisplayDeviceStage stage;
    oserr_t                    status;

    (void)argument;
    status = __Now(&g_device.Hotplug.LastRoundAt);
    if (status != OS_EOK) {
        WARNING("bcm-display: reading monotonic clock failed (%u), the first hot plug times are not exact", status);
        g_device.Hotplug.LastRoundAt = g_startedAt;
    }
    BcmDisplayDetect(&g_device, cancellationToken);

    // The unload cancels the job before it stops the platform.
    if (usched_is_cancelled(cancellationToken)) {
        return;
    }
    usched_mtx_lock(&g_lock);
    __StartService();
    stage = g_device.Stage;
    usched_mtx_unlock(&g_lock);

    // A failed start of the service stops the platform, and then there is no register
    // to look at.
    if (stage != BcmDisplayDeviceServing) {
        return;
    }
    while (!usched_is_cancelled(cancellationToken)) {
        __RunNextHotplugRound(cancellationToken);
    }
}

static void
__StartIfReady(void)
{
    oserr_t status;

    if (g_device.Stage != BcmDisplayDeviceCollecting || !__AllNodesPresent()) {
        return;
    }

    g_device.Server = __crt_get_module_server();
    g_device.Authenticate = DisplayAuthenticateVali;
    g_device.WakeWorker = __WakeWorker;

    status = __Now(&g_startedAt);
    if (status != OS_EOK) {
        ERROR("bcm-display: reading monotonic clock failed: %u", status);
        g_device.Stage = BcmDisplayDeviceStopped;
        return;
    }

    status = __OpenEvent(&g_event, &g_device.EventDescriptor);
    if (status != OS_EOK) {
        __CloseEvent(&g_event);
        g_device.Stage = BcmDisplayDeviceStopped;
        return;
    }
    status = __OpenEvent(&g_hotplugEvent, &g_device.Hotplug.Descriptor);
    if (status != OS_EOK) {
        WARNING("bcm-display: no event for the hot plug lines (%u), the hot plug state is polled", status);
        __CloseEvent(&g_hotplugEvent);
    }

    status = BcmDisplayPlatformStart(&g_device);
    if (status != OS_EOK) {
        if (g_device.StartStep < BcmDisplayStartInterruptsReserved) {
            __CloseEvents();
        }
        g_device.Stage = BcmDisplayDeviceStopped;
        return;
    }

    g_device.Stage = BcmDisplayDeviceDetecting;
    g_detect = usched_job_queue(__DetectionJob, NULL);
    if (g_detect == UUID_INVALID) {
        ERROR("bcm-display: queueing detection job failed, the display starts without looking for a monitor");

        // Without the job nobody looks at the monitor after an interrupt.
        BcmDisplayHotplugLinesDisable(&g_device);
        __StartService();
    }
}

static void
__RegisterDevice(
    _In_ const struct sys_device* description)
{
    PlatformDevice_t*       platform;
    enum BcmDisplaySoC      soc = BcmDisplaySoCBcm2711;
    enum BcmDisplayNodeSlot slot = BcmDisplayNodeHvs;
    oserr_t                 status;

    platform = __ConvertDescription(description);
    if (platform == NULL) {
        return;
    }

    status = BcmDisplayClassifyNode(platform, &soc, &slot);
    if (status != OS_EOK) {
        ERROR("bcm-display %u: unrecognized compatible \"%s\"", platform->Base.Id, platform->Compatibles);
        __FreeDescription(&platform->Base);
        return;
    }

    if (g_device.Nodes[slot] != NULL) {
        WARNING("bcm-display %u: slot %u already registered, ignoring duplicate", platform->Base.Id, slot);
        __FreeDescription(&platform->Base);
        return;
    }
    if (g_device.Nodes[BcmDisplayNodeHvs] != NULL ||
        g_device.Nodes[BcmDisplayNodePixelValve] != NULL ||
        g_device.Nodes[BcmDisplayNodeHdmi0] != NULL) {
        if (g_device.SoC != soc) {
            ERROR("bcm-display %u: mixed SoC node ignored", platform->Base.Id);
            __FreeDescription(&platform->Base);
            return;
        }
    } else {
        g_device.SoC = soc;
    }

    NOTICE("bcm-display %u: registered \"%s\" (slot %u)", platform->Base.Id, platform->Compatibles, slot);
    g_device.Nodes[slot] = platform;
    __StartIfReady();
}

// deviced answers the setup job's question for the graphics drivers with
// one event for each device. It runs on the job that reads the I/O set.
static void
__OnProtocolDevice(
    _In_ gracht_client_t* client,
    _In_ void*            context,
    _In_ const uuid_t     deviceId,
    _In_ const uuid_t     driverId,
    _In_ const uint16_t   protocolId)
{
    (void)client;
    (void)context;
    BcmDisplayRenderDeviceFound(&g_device, deviceId, driverId, protocolId);
}

static const struct sys_device_client_events g_deviceEvents = {
    .protocol_device = __OnProtocolDevice
};

oserr_t
OnLoad(void)
{
    int result;

    usched_mtx_init(&g_lock, USCHED_MUTEX_PLAIN);
    usched_mtx_init(&g_event.Lock, USCHED_MUTEX_PLAIN);
    usched_cnd_init(&g_event.Wakeup);
    usched_mtx_init(&g_hotplugEvent.Lock, USCHED_MUTEX_PLAIN);
    usched_cnd_init(&g_hotplugEvent.Wakeup);
    g_device.ModuleLock = &g_lock;
    BcmDisplayRenderInitialize(&g_device);
    BcmDisplayRenderWaitInitialize(&g_device);

    result = gracht_server_register_protocol(__crt_get_module_server(), &ctt_driver_server_protocol);
    if (result != 0) {
        ERROR("bcm-display: registering driver protocol failed: %i", result);
        return OS_EUNKNOWN;
    }

    // This only names the handlers of deviced's events to the client. The
    // setup job asks deviced to send them before its first search (render.c).
    result = sys_device_client_register(GetGrachtClient(), &g_deviceEvents);
    if (result != 0) {
        ERROR("bcm-display: registering for deviced events failed: %i", result);
        return OS_EUNKNOWN;
    }

    g_worker = usched_job_queue(__WorkerJob, NULL);
    if (g_worker == UUID_INVALID) {
        ERROR("bcm-display: queueing worker job failed");
        return OS_EOOM;
    }

    g_setup = usched_job_queue(BcmDisplayRenderSetupJob, &g_device);
    if (g_setup == UUID_INVALID) {
        ERROR("bcm-display: queueing render source setup job failed");
        return OS_EOOM;
    }

    g_renderWait = usched_job_queue(BcmDisplayRenderWaitJob, &g_device);
    if (g_renderWait == UUID_INVALID) {
        ERROR("bcm-display: queueing render wait job failed");
        return OS_EOOM;
    }
    return OS_EOK;
}

static void
__StopService(void)
{
    uint64_t now;
    oserr_t  status;

    for (uint32_t step = 0; step < __UNLOAD_STEPS; step++) {
        status = BcmDisplayServiceStop(&g_device);
        if (status != OS_EBUSY) {
            return;
        }
        if (usched_job_sleep_us(BCM_DISPLAY_RETRY_SLEEP_NS / NSEC_PER_USEC) != 0) {
            WARNING_ONCE(bcm_display_unload_sleep, "bcm-display: unload sleep failed: %i", errno);
        }
        if (__Now(&now) != OS_EOK) {
            continue;
        }
        BcmDisplayServiceStep(&g_device, now);
    }
    ERROR("bcm-display: display service stayed busy during unload");
}

void
OnUnload(void)
{
    oserr_t status;
    int     exitCode;

    // A start that runs now ends first, so g_detect names its job, and no later
    // node begins another start.
    usched_mtx_lock(&g_lock);
    if (g_device.Stage == BcmDisplayDeviceCollecting) {
        g_device.Stage = BcmDisplayDeviceStopped;
    }
    usched_mtx_unlock(&g_lock);

    // The detection job starts the display service, so it ends before anything
    // is stopped. A job that has ended cannot be cancelled any more (ENOENT).
    if (g_detect != UUID_INVALID) {
        if (usched_job_cancel(g_detect) != 0 && errno != ENOENT) {
            ERROR("bcm-display: cancelling detection job failed: %i", errno);
            return;
        }
        __Wake(&g_hotplugEvent);
        if (usched_job_join(g_detect, &exitCode) != 0) {
            ERROR("bcm-display: joining detection job failed: %i", errno);
            return;
        }
        g_detect = UUID_INVALID;
    }

    if (g_worker != UUID_INVALID) {
        if (usched_job_cancel(g_worker) != 0) {
            ERROR("bcm-display: cancelling worker job failed: %i", errno);
            return;
        }
        __WakeWorker();
        if (usched_job_join(g_worker, &exitCode) != 0) {
            ERROR("bcm-display: joining worker job failed: %i", errno);
            return;
        }
        g_worker = UUID_INVALID;
    }

    // Stopping the render wait job wakes the futex word it waits on, while
    // the record is still mapped, so the join does not wait for the held
    // present's deadline. The job reads the display service, so it ends
    // before the service stops.
    if (g_renderWait != UUID_INVALID) {
        BcmDisplayRenderWaitStop(&g_device);
        if (usched_job_join(g_renderWait, &exitCode) != 0) {
            ERROR("bcm-display: joining render wait job failed: %i", errno);
            return;
        }
        g_renderWait = UUID_INVALID;
    }

    // The setup job reports its queued sources as cancelled and ends. A wait
    // for deviced ends at once, a wait for the graphics service within
    // BCM_DISPLAY_GRAPHICS_CALL_TIMEOUT_MS. The job needs the display service
    // for its reports, so it ends before the service stops.
    if (g_setup != UUID_INVALID) {
        BcmDisplayRenderStop(&g_device);
        if (usched_job_join(g_setup, &exitCode) != 0) {
            ERROR("bcm-display: joining render source setup job failed: %i", errno);
            return;
        }
        g_setup = UUID_INVALID;
    }
    sys_device_client_unregister(GetGrachtClient());
    BcmDisplayRenderCloseSessions(&g_device);

    // The cleanup job of the session handles calls display-common and reads
    // the registration, so it ends first, then the registration goes, and
    // only then does the display service stop (the top of
    // modules/graphics/session-handle/service.c).
    if (g_sessionCleanup != UUID_INVALID) {
        usched_mtx_lock(&g_lock);
        SessionHandleServiceStop(&g_device.SessionHandles);
        usched_mtx_unlock(&g_lock);
        if (usched_job_join(g_sessionCleanup, &exitCode) != 0) {
            ERROR("bcm-display: joining the cleanup job of the session handles failed: %i", errno);
            return;
        }
        g_sessionCleanup = UUID_INVALID;
    }
    SessionHandleServiceClose(&g_device.SessionHandles);

    usched_mtx_lock(&g_lock);
    __StopService();
    if (g_device.ServiceStep == BcmDisplayServiceNone && g_device.StartStep != BcmDisplayStartNone) {
        status = BcmDisplayPlatformStop(&g_device);
        if (status != OS_EOK) {
            ERROR("bcm-display: platform stop during unload failed: %u", status);
        }
    }
    if (g_device.StartStep == BcmDisplayStartNone) {
        __CloseEvents();
        for (uint32_t i = 0; i < BcmDisplayNodeCount; i++) {
            if (g_device.Nodes[i] != NULL) {
                __FreeDescription(&g_device.Nodes[i]->Base);
                g_device.Nodes[i] = NULL;
            }
        }
    }
    BcmDisplayDetectionFree(&g_device);
    g_device.Stage = BcmDisplayDeviceStopped;
    usched_mtx_unlock(&g_lock);
}

// Wakes the job of event when descriptor is its descriptor.
static bool
__TakeSignal(
    _In_ struct __Event* event,
    _In_ int             descriptor)
{
    usched_mtx_lock(&event->Lock);
    if (event->State != __EventInIoSet || descriptor != event->Descriptor) {
        usched_mtx_unlock(&event->Lock);
        return false;
    }
    __TakeEventCounter(event);
    event->WakeRequested = true;
    usched_cnd_notify_one(&event->Wakeup);
    usched_mtx_unlock(&event->Lock);
    return true;
}

oserr_t
OnEvent(
    _In_ struct ioset_event* event)
{
    if (event == NULL || !(event->events & IOSETSYN)) {
        return OS_ENOENT;
    }

    if (__TakeSignal(&g_event, event->data.iod) || __TakeSignal(&g_hotplugEvent, event->data.iod)) {
        return OS_EOK;
    }
    return OS_ENOENT;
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

    usched_mtx_lock(&g_lock);
    serving = g_device.Stage == BcmDisplayDeviceServing &&
              g_device.Nodes[BcmDisplayNodeHvs] != NULL &&
              g_device.Nodes[BcmDisplayNodeHvs]->Base.Id == deviceId;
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
        ERROR("bcm-display %u: answering protocol query failed: %i", deviceId, result);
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
        WARNING("bcm-display: answering driver ioctl failed: %i", result);
    }
}
