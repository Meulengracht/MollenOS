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
 * Screen Output
 * - See screen.h for what the output does.
 * - Threads: ScreenOutputJob runs on a job of its own, and the log reader job calls
 *   ScreenOutputRowsDrawn. The other functions are called from event handlers, which
 *   run on the gracht server loop. Lock protects every field of the output. The
 *   session is only used by the job. The log reader job makes its call with the names
 *   that the image keeps.
 * - Locks: Lock is taken before the drawing lock of the console, never after it.
 *   No job makes a call to the driver with one of the two held. A display driver
 *   calls inhibit of syslogd with its own lock held, and it needs that lock to
 *   answer a call. So a call that waits here with a lock that inhibit needs would
 *   never end.
 * - The driver sends presented and released on its own time. The handlers change
 *   the target of the console themselves, as the job can be waiting for an answer
 *   then.
 */

#include <errno.h>
#include <gracht/link/vali.h>
#include <internal/_utils.h>
#include <os/services/lookup.h>
#include <os/shm.h>
#include <os/syslog.h>
#include <os/usched/cond.h>
#include <os/usched/job.h>
#include <os/usched/mutex.h>
#include <os/usched/usched.h>
#include <string.h>
#include <time.h>

#include "console/console.h"
#include "console/fb.h"
#include "reader.h"
#include "screen.h"
#include "screen_session.h"

#include <sys_device_service_client.h>

// Images a console session can have: the one it shows, and a new one of another
// size while the old one is still on the screen.
#define __SCREEN_IMAGES 2

// Stands for no image in Current and in the results of the searches.
#define __SCREEN_NO_IMAGE __SCREEN_IMAGES

// How long the job waits before it checks for cancellation again, in
// microseconds.
#define __SCREEN_WAIT_US (1000 * 1000)

// How often the job reads the modes again when the list changed before it could
// apply its choice. A list changes when a cable moves, so a second change in the
// few milliseconds of one try is not expected.
#define __SCREEN_APPLY_ATTEMPTS 3

// The largest mode the console uses when the monitor prefers a larger one. The text
// has a fixed size in pixels and would be very small on a 3840x2160 monitor.
#define __SCREEN_MAX_WIDTH  1920U
#define __SCREEN_MAX_HEIGHT 1080U
#define __SCREEN_REFRESH_HZ 60U

// Bit 0 of the flags of a mode: the monitor prefers it.
#define __SCREEN_MODE_PREFERRED 1U

// The console image has 32 bit pixels, XRGB8888.
#define __SCREEN_BYTES_PER_PIXEL 4U

/**
 * @brief Where an image of the console is.
 * FREE: There is no image.
 * HIDDEN: Not on the screen.
 * SHOWN: On the screen, between presented and released.
 */
enum __ScreenImageState {
    __SCREEN_IMAGE_FREE,
    __SCREEN_IMAGE_HIDDEN,
    __SCREEN_IMAGE_SHOWN
};

/**
 * @brief Whether the log has a line that the rows of an image could not be sent.
 */
enum __ScreenRowsReport {
    __SCREEN_ROWS_REPORT_NONE,
    __SCREEN_ROWS_REPORT_LOGGED
};

/**
 * @brief One console image. Reference names it in the calls and events of the
 * driver. Mapping is the attachment of its memory, and Pixels the address of it.
 * Video describes the pixels for the console.
 * RowCalls tells whether the display must hear of the rows that are drawn. DriverId
 * and Session are where the image belongs to, for that call. ChangedRows are the
 * rows it has not heard of yet, one range that covers all of them. It is only filled
 * while the image is SHOWN and RowCalls says so. RowsReport starts again with every
 * call that was sent.
 */
typedef struct __ScreenImage {
    enum __ScreenImageState      State;
    struct ctt_displayobjectref  Reference;
    OSHandle_t                   Mapping;
    void*                        Pixels;
    OSBootVideoDescriptor_t      Video;
    enum ScreenSessionRows       RowCalls;
    uuid_t                       DriverId;
    struct ctt_displaysessionref Session;
    FramebufferRows_t            ChangedRows;
    enum __ScreenRowsReport      RowsReport;
} __ScreenImage_t;

/**
 * @brief Whether the console must be applied (again).
 * NONE: Nothing to do.
 * NEEDED: The session is new, or the output changed.
 * AFTER_EVENT: The same, but both images are still in use. The next presented or
 *              released event makes it NEEDED.
 */
enum __ScreenUpdate {
    __SCREEN_UPDATE_NONE,
    __SCREEN_UPDATE_NEEDED,
    __SCREEN_UPDATE_AFTER_EVENT
};

/**
 * @brief What the job does next.
 */
enum __ScreenWork {
    // The session ends: its driver is not in use anymore, or the job is cancelled.
    __SCREEN_WORK_END,
    // Give back an image that is neither shown nor applied.
    __SCREEN_WORK_RELEASE,
    // Read the modes and apply the console.
    __SCREEN_WORK_APPLY
};

/**
 * @brief The screen output. Lock protects every field, see the file comment.
 * Changed is signalled when the job may have something to do. DeviceId and
 * DriverId name the display while State is SCREEN_OUTPUT_CONNECTED. EventCount
 * counts the presented and released events of the images. Current is the index of
 * the image that was applied last, or __SCREEN_NO_IMAGE.
 */
typedef struct __ScreenOutput {
    struct usched_mtx      Lock;
    struct usched_cnd      Changed;
    enum ScreenOutputState State;
    uuid_t                 DeviceId;
    uuid_t                 DriverId;
    enum __ScreenUpdate    Update;
    uint32_t               EventCount;
    __ScreenImage_t        Images[__SCREEN_IMAGES];
    int                    Current;
} __ScreenOutput_t;

/**
 * @brief The mode the console is applied in, and the number of the list that its
 * index belongs to.
 */
typedef struct __ScreenMode {
    uint32_t               Index;
    uint32_t               ListNumber;
    struct ctt_displaymode Mode;
} __ScreenMode_t;

static __ScreenOutput_t g_output;

static int
__IsSameImage(
    _In_ const struct ctt_displayobjectref* left,
    _In_ const struct ctt_displayobjectref* right)
{
    return left->Slot == right->Slot && left->Generation == right->Generation && left->Type == right->Type;
}

// Finds the image an event names. The caller holds Lock.
static __ScreenImage_t*
__FindImage(
    _In_ const struct ctt_displayobjectref* reference)
{
    for (int i = 0; i < __SCREEN_IMAGES; i++) {
        if (g_output.Images[i].State != __SCREEN_IMAGE_FREE &&
            __IsSameImage(&g_output.Images[i].Reference, reference)) {
            return &g_output.Images[i];
        }
    }
    return NULL;
}

// Notes an event of an image, and wakes the job. The caller holds Lock.
static void
__NoteImageEvent(void)
{
    g_output.EventCount++;
    if (g_output.Update == __SCREEN_UPDATE_AFTER_EVENT) {
        g_output.Update = __SCREEN_UPDATE_NEEDED;
    }
    usched_cnd_notify_all(&g_output.Changed);
}

// Tells whether the session is the one of the display in use. The caller holds
// Lock.
static int
__IsInUse(
    _In_ const ScreenSession_t* session)
{
    return g_output.State == SCREEN_OUTPUT_CONNECTED &&
           g_output.DeviceId == session->DeviceId && g_output.DriverId == session->DriverId;
}

static void
__SetState(
    _In_ enum ScreenOutputState state)
{
    usched_mtx_lock(&g_output.Lock);
    g_output.State = state;
    usched_mtx_unlock(&g_output.Lock);
}

void
ScreenOutputInitialize(void)
{
    memset(&g_output, 0, sizeof(g_output));
    usched_mtx_init(&g_output.Lock, USCHED_MUTEX_PLAIN);
    usched_cnd_init(&g_output.Changed);
    g_output.State    = SCREEN_OUTPUT_STARTING;
    g_output.DeviceId = UUID_INVALID;
    g_output.DriverId = UUID_INVALID;
    g_output.Update   = __SCREEN_UPDATE_NONE;
    g_output.Current  = __SCREEN_NO_IMAGE;
}

enum ScreenOutputState
ScreenOutputGetState(void)
{
    enum ScreenOutputState state;

    usched_mtx_lock(&g_output.Lock);
    state = g_output.State;
    usched_mtx_unlock(&g_output.Lock);
    return state;
}

void
ScreenOutputDriverFound(
    _In_ uuid_t   deviceId,
    _In_ uuid_t   driverId,
    _In_ uint16_t protocolId)
{
    enum ScreenOutputState state;
    uuid_t                 deviceInUse;
    uuid_t                 driverInUse;

    if (protocolId != SERVICE_CTT_DISPLAY_ID) {
        return;
    }

    // deviced can report the same driver twice, as an answer and as an event for
    // a new driver. Another driver for the device in use means that the driver
    // before it is gone. The job sees that and ends its session.
    usched_mtx_lock(&g_output.Lock);
    state       = g_output.State;
    deviceInUse = g_output.DeviceId;
    driverInUse = g_output.DriverId;
    if (state == SCREEN_OUTPUT_WAITING || (state == SCREEN_OUTPUT_CONNECTED && deviceInUse == deviceId)) {
        g_output.State    = SCREEN_OUTPUT_CONNECTED;
        g_output.DeviceId = deviceId;
        g_output.DriverId = driverId;
        usched_cnd_notify_all(&g_output.Changed);
    }
    usched_mtx_unlock(&g_output.Lock);

    if (state != SCREEN_OUTPUT_CONNECTED) {
        return;
    }
    if (deviceInUse != deviceId) {
        DEBUG("syslogd: display %u is not used, the log is drawn on display %u", deviceId, deviceInUse);
    } else if (driverInUse != driverId) {
        DEBUG("syslogd: display %u has a new driver %u", deviceId, driverId);
    }
}

void
ScreenOutputDeviceRemoved(
    _In_ uuid_t deviceId)
{
    int removed = 0;

    usched_mtx_lock(&g_output.Lock);
    if (g_output.State == SCREEN_OUTPUT_CONNECTED && g_output.DeviceId == deviceId) {
        g_output.State    = SCREEN_OUTPUT_WAITING;
        g_output.DeviceId = UUID_INVALID;
        g_output.DriverId = UUID_INVALID;
        usched_cnd_notify_all(&g_output.Changed);
        removed = 1;
    }
    usched_mtx_unlock(&g_output.Lock);

    if (removed) {
        DEBUG("syslogd: display %u was removed, waiting for another display", deviceId);
    }
}

void
ScreenOutputPresented(
    _In_ uint32_t                           output,
    _In_ const struct ctt_displayobjectref* image)
{
    __ScreenImage_t* shown;
    oserr_t          status;

    if (output != SCREEN_SESSION_OUTPUT) {
        return;
    }

    // The console gets the target with Lock held, so the job cannot unmap the
    // image in between.
    usched_mtx_lock(&g_output.Lock);
    shown = __FindImage(image);
    if (shown == NULL) {
        usched_mtx_unlock(&g_output.Lock);
        return;
    }
    shown->State = __SCREEN_IMAGE_SHOWN;
    ConsoleSetTarget(&shown->Video, shown->Pixels);
    __NoteImageEvent();
    usched_mtx_unlock(&g_output.Lock);

    // This is the first target of the console when the loader found no
    // framebuffer.
    status = LogReaderStart();
    if (status != OS_EOK) {
        ERROR("syslogd: starting the log reader for the display failed: %u", status);
    }
    NOTICE("syslogd: console image %u is on the screen", image->Slot);
}

void
ScreenOutputReleased(
    _In_ const struct ctt_displayobjectref* image)
{
    __ScreenImage_t* hidden;

    usched_mtx_lock(&g_output.Lock);
    hidden = __FindImage(image);
    if (hidden == NULL) {
        usched_mtx_unlock(&g_output.Lock);
        return;
    }
    hidden->State             = __SCREEN_IMAGE_HIDDEN;
    hidden->ChangedRows.Count = 0;
    ConsoleDropTarget(hidden->Pixels);
    __NoteImageEvent();
    usched_mtx_unlock(&g_output.Lock);
    NOTICE("syslogd: console image %u is off the screen", image->Slot);
}

// Makes the changed rows of an image cover more rows. The caller holds Lock.
static void
__AddChangedRows(
    _InOut_ __ScreenImage_t*         image,
    _In_    const FramebufferRows_t* rows)
{
    FramebufferRows_t* changed = &image->ChangedRows;
    uint32_t           end;

    if (changed->Count == 0) {
        *changed = *rows;
        return;
    }

    end = changed->First + changed->Count;
    if (rows->First + rows->Count > end) {
        end = rows->First + rows->Count;
    }
    if (rows->First < changed->First) {
        changed->First = rows->First;
    }
    changed->Count = end - changed->First;
}

// Notes the rows of a draw for the image that was drawn on. The boot framebuffer is no
// image, and an image can be off the screen by now.
static void
__NoteDrawnRows(
    _In_ const ConsoleChange_t* change)
{
    if (change->Rows.Count == 0) {
        return;
    }

    usched_mtx_lock(&g_output.Lock);
    for (int i = 0; i < __SCREEN_IMAGES; i++) {
        __ScreenImage_t* image = &g_output.Images[i];

        if (image->State == __SCREEN_IMAGE_SHOWN && image->Pixels == change->Pixels &&
            image->RowCalls == SCREEN_SESSION_ROWS_NEEDED) {
            __AddChangedRows(image, &change->Rows);
        }
    }
    usched_mtx_unlock(&g_output.Lock);
}

/**
 * @brief Takes the changed rows of an image, to send them without a lock.
 *
 * @param imageOut Receives a copy of the image with the rows.
 * @return Nonzero when the image has rows to send.
 */
static int
__TakeChangedRows(
    _In_  int              index,
    _Out_ __ScreenImage_t* imageOut)
{
    usched_mtx_lock(&g_output.Lock);
    *imageOut = g_output.Images[index];
    g_output.Images[index].ChangedRows.Count = 0;
    usched_mtx_unlock(&g_output.Lock);
    return imageOut->ChangedRows.Count != 0;
}

/**
 * @brief Notes how the call for the rows of an image went. Rows that were not sent
 * are kept, unless the image left the screen meanwhile.
 *
 * @param sent The copy of the image from __TakeChangedRows.
 * @return Nonzero when the failure needs a line in the log. Only the first failure in a
 *         row does, as every line is drawn and makes the next call.
 */
static int
__NoteRowsCall(
    _In_ const __ScreenImage_t* sent,
    _In_ oserr_t                status)
{
    __ScreenImage_t* image;
    int              isLineNeeded = 0;

    usched_mtx_lock(&g_output.Lock);
    image = __FindImage(&sent->Reference);
    if (image != NULL && status == OS_EOK) {
        image->RowsReport = __SCREEN_ROWS_REPORT_NONE;
    } else if (image != NULL && image->State == __SCREEN_IMAGE_SHOWN) {
        __AddChangedRows(image, &sent->ChangedRows);
        isLineNeeded      = image->RowsReport == __SCREEN_ROWS_REPORT_NONE;
        image->RowsReport = __SCREEN_ROWS_REPORT_LOGGED;
    }
    usched_mtx_unlock(&g_output.Lock);
    return isLineNeeded;
}

void
ScreenOutputRowsDrawn(
    _In_ const ConsoleChange_t* change)
{
    __ScreenImage_t image;
    oserr_t         status;
    int             error;

    __NoteDrawnRows(change);
    for (int i = 0; i < __SCREEN_IMAGES; i++) {
        if (!__TakeChangedRows(i, &image)) {
            continue;
        }

        status = ScreenSessionUpdateRows(
            image.DriverId,
            &image.Session,
            &image.Reference,
            image.ChangedRows.First,
            image.ChangedRows.Count
        );
        error = errno;
        if (__NoteRowsCall(&image, status)) {
            WARNING("syslogd: the rows drawn on console image %u could not be sent: errno %i, trying again",
                    image.Reference.Slot, error);
        }
    }
}

void
ScreenOutputChanged(
    _In_ uint32_t output)
{
    if (output != SCREEN_SESSION_OUTPUT) {
        return;
    }

    usched_mtx_lock(&g_output.Lock);
    g_output.Update = __SCREEN_UPDATE_NEEDED;
    usched_cnd_notify_all(&g_output.Changed);
    usched_mtx_unlock(&g_output.Lock);
}

/**
 * @brief Asks deviced for the display drivers it has, and for an event for each
 * new one. The answers arrive as protocol_device events, which main.c passes to
 * ScreenOutputDriverFound.
 *
 * The serial output asks for its own events, but not on a board where the kernel
 * prints to serial. So this job subscribes by itself. deviced keeps one
 * subscription for syslogd, also when both ask.
 *
 * @return OS_EOK, the error from OSServiceWaitForDevice, or OS_EUNKNOWN when a
 *         message could not be sent.
 */
static oserr_t
__FindDrivers(void)
{
    struct vali_link_message subscribe;
    struct vali_link_message query;
    oserr_t                  status;

    // deviced starts after syslogd. This job has nothing else to do until then,
    // so it waits without a limit.
    status = OSServiceWaitForDevice(0);
    if (status != OS_EOK) {
        ERROR("syslogd: waiting for the device service failed: %u", status);
        return status;
    }

    // Subscribe before asking, so a driver that registers between the two calls is
    // still reported.
    subscribe = (struct vali_link_message)VALI_MSG_INIT_HANDLE(OSServiceGetDevice());
    if (sys_device_subscribe(GetGrachtClient(), &subscribe.base) != 0) {
        ERROR("syslogd: subscribing to display drivers failed: errno %i", errno);
        return OS_EUNKNOWN;
    }

    query = (struct vali_link_message)VALI_MSG_INIT_HANDLE(OSServiceGetDevice());
    if (sys_device_get_devices_by_protocol(GetGrachtClient(), &query.base, SERVICE_CTT_DISPLAY_ID) != 0) {
        ERROR("syslogd: asking for the display drivers failed: errno %i", errno);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

/**
 * @brief Waits for Changed, but at most __SCREEN_WAIT_US, so the caller can check
 * for cancellation. The caller holds Lock.
 *
 * @return OS_EOK, also when the time is up, or OS_EUNKNOWN when the clock could
 *         not be read or the wait failed.
 */
static oserr_t
__WaitForChange(void)
{
    struct timespec until;

    if (usched_deadline_after_us(__SCREEN_WAIT_US, &until) != 0) {
        return OS_EUNKNOWN;
    }
    if (usched_cnd_timedwait(&g_output.Changed, &g_output.Lock, &until) != 0 && errno != ETIME) {
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

/**
 * @brief Waits until a display driver is in use, or the job is cancelled.
 *
 * @param cancellationToken Token of the job.
 * @param sessionOut Receives an unopened session for the driver.
 * @return OS_EOK, OS_ECANCELLED, or OS_EUNKNOWN when the wait failed.
 */
static oserr_t
__WaitForDriver(
    _In_  void*            cancellationToken,
    _Out_ ScreenSession_t* sessionOut)
{
    oserr_t status = OS_EOK;

    memset(sessionOut, 0, sizeof(ScreenSession_t));
    usched_mtx_lock(&g_output.Lock);
    while (status == OS_EOK && g_output.State != SCREEN_OUTPUT_CONNECTED) {
        if (usched_is_cancelled(cancellationToken)) {
            status = OS_ECANCELLED;
        } else {
            status = __WaitForChange();
        }
    }
    sessionOut->DeviceId = g_output.DeviceId;
    sessionOut->DriverId = g_output.DriverId;
    usched_mtx_unlock(&g_output.Lock);

    if (status == OS_EUNKNOWN) {
        ERROR("syslogd: waiting for a display driver failed: errno %i", errno);
    }
    return status;
}

/**
 * @brief Finds an image that is not on the screen and was not applied last. The
 * driver never shows it again. The caller holds Lock.
 *
 * @return Index of the image, or __SCREEN_NO_IMAGE.
 */
static int
__FindUnusedImage(void)
{
    for (int i = 0; i < __SCREEN_IMAGES; i++) {
        if (g_output.Images[i].State == __SCREEN_IMAGE_HIDDEN && i != g_output.Current) {
            return i;
        }
    }
    return __SCREEN_NO_IMAGE;
}

/**
 * @brief Waits until the job has something to do.
 *
 * @param session The open session.
 * @param cancellationToken Token of the job.
 * @param imageOut Receives the index of the image for __SCREEN_WORK_RELEASE.
 */
static enum __ScreenWork
__WaitForWork(
    _In_  const ScreenSession_t* session,
    _In_  void*                  cancellationToken,
    _Out_ int*                   imageOut)
{
    enum __ScreenWork work = __SCREEN_WORK_END;
    oserr_t           status = OS_EOK;

    usched_mtx_lock(&g_output.Lock);
    while (__IsInUse(session) && !usched_is_cancelled(cancellationToken)) {
        *imageOut = __FindUnusedImage();
        if (*imageOut != __SCREEN_NO_IMAGE) {
            work = __SCREEN_WORK_RELEASE;
            break;
        }

        if (g_output.Update == __SCREEN_UPDATE_NEEDED) {
            work = __SCREEN_WORK_APPLY;
            break;
        }

        status = __WaitForChange();
        if (status != OS_EOK) {
            break;
        }
    }
    usched_mtx_unlock(&g_output.Lock);

    if (status != OS_EOK) {
        ERROR("syslogd: waiting for the display failed: errno %i", errno);
    }
    return work;
}

/**
 * @brief Forgets an image and unmaps it. The console stops drawing on it first.
 * Does nothing for a place without an image.
 *
 * @param index Index of the image.
 * @param referenceOut Receives the reference, for a release_image.
 */
static void
__UnmapImage(
    _In_  int                          index,
    _Out_ struct ctt_displayobjectref* referenceOut)
{
    __ScreenImage_t image;
    oserr_t         status;

    // An event that names the image finds nothing from here on, so it cannot
    // become the target again.
    usched_mtx_lock(&g_output.Lock);
    image = g_output.Images[index];
    if (image.State == __SCREEN_IMAGE_FREE) {
        usched_mtx_unlock(&g_output.Lock);
        return;
    }
    memset(&g_output.Images[index], 0, sizeof(__ScreenImage_t));
    g_output.Images[index].State = __SCREEN_IMAGE_FREE;
    if (g_output.Current == index) {
        g_output.Current = __SCREEN_NO_IMAGE;
    }
    ConsoleDropTarget(image.Pixels);
    usched_mtx_unlock(&g_output.Lock);

    *referenceOut = image.Reference;
    status = SHMRelease(&image.Mapping);
    if (status != OS_EOK) {
        ERROR("syslogd: unmapping console image %u failed: %u", image.Reference.Slot, status);
    }
}

// Gives an image back to the driver. syslogd has forgotten the image after this, also
// when the driver refuses it, so a refusal is only logged. The caller finds a lost
// session in Link.
static void
__ReleaseImage(
    _InOut_ ScreenSession_t* session,
    _In_    int              index)
{
    struct ctt_displayobjectref reference;
    oserr_t                     status;

    __UnmapImage(index, &reference);
    status = ScreenSessionReleaseImage(session, &reference);
    if (status != OS_EOK) {
        ERROR("syslogd: releasing console image %u failed: %u", reference.Slot, status);
        return;
    }
    NOTICE("syslogd: console image %u is released", reference.Slot);
}

static int
__FitsConsole(
    _In_ const struct ctt_displaymode* mode)
{
    return mode->Width <= __SCREEN_MAX_WIDTH && mode->Height <= __SCREEN_MAX_HEIGHT;
}

// Tells whether a mode is 1920x1080 at 60 Hz. The refresh rate is in millihertz and
// is rounded, as many monitors report 59.94 Hz.
static int
__IsLargestConsoleMode(
    _In_ const struct ctt_displaymode* mode)
{
    return mode->Width == __SCREEN_MAX_WIDTH && mode->Height == __SCREEN_MAX_HEIGHT &&
           (mode->RefreshRate + 500U) / 1000U == __SCREEN_REFRESH_HZ;
}

/**
 * @brief Reads the modes of the output and chooses the one of the console: the
 * mode the monitor prefers when it is not larger than 1920x1080. Otherwise
 * 1920x1080 at 60 Hz when the list has it, and the preferred mode when it does
 * not. A list without a preferred mark starts with its best mode.
 *
 * @return OS_EOK, OS_ENOTSUPPORTED when the output has no mode, or the error of a
 *         call. OS_ENOENT when the list changed meanwhile.
 */
static oserr_t
__ChooseMode(
    _InOut_ ScreenSession_t* session,
    _Out_   __ScreenMode_t*  modeOut)
{
    struct ctt_displayoutputinfo info;
    __ScreenMode_t               preferred = { 0 };
    __ScreenMode_t               largest = { .Index = UINT32_MAX };
    struct ctt_displaymode       mode;
    oserr_t                      status;

    status = ScreenSessionGetOutput(session, &info);
    if (status != OS_EOK) {
        return status;
    }
    if (info.ModeCount == 0) {
        return OS_ENOTSUPPORTED;
    }

    for (uint32_t i = 0; i < info.ModeCount; i++) {
        status = ScreenSessionGetMode(session, i, &mode);
        if (status != OS_EOK) {
            return status;
        }

        if (i == 0 || (mode.Flags & __SCREEN_MODE_PREFERRED) != 0) {
            preferred.Index = i;
            preferred.Mode  = mode;
        }
        if (largest.Index == UINT32_MAX && __IsLargestConsoleMode(&mode)) {
            largest.Index = i;
            largest.Mode  = mode;
        }
    }

    *modeOut = preferred;
    if (!__FitsConsole(&preferred.Mode) && largest.Index != UINT32_MAX) {
        *modeOut = largest;
    }
    modeOut->ListNumber = info.ListNumber;
    return OS_EOK;
}

/**
 * @brief Describes an image that fills a mode, for the driver and for the console.
 *
 * @return OS_EOK, or OS_ENOTSUPPORTED when the console cannot draw in the mode.
 */
static oserr_t
__DescribeImage(
    _In_  const ScreenSession_t*              session,
    _In_  const struct ctt_displaymode*       mode,
    _Out_ struct ctt_displayimagedescription* descriptionOut,
    _Out_ OSBootVideoDescriptor_t*            videoOut)
{
    uint64_t stride = (uint64_t)mode->Width * __SCREEN_BYTES_PER_PIXEL;

    stride = ((stride + session->StrideAlignment - 1) / session->StrideAlignment) * session->StrideAlignment;
    if (stride > UINT32_MAX) {
        return OS_ENOTSUPPORTED;
    }

    *descriptionOut = (struct ctt_displayimagedescription) {
        .Format = CTT_DISPLAYFORMAT_XRGB8888,
        .Layout = CTT_DISPLAYLAYOUT_LINEAR,
        .Width  = mode->Width,
        .Height = mode->Height,
        .Stride = (uint32_t)stride,
        .Offset = 0
    };

    // XRGB8888 has red in bits 16 to 23, green in 8 to 15 and blue in 0 to 7. The
    // scaler ignores the high byte, so there is no alpha component.
    *videoOut = (OSBootVideoDescriptor_t) {
        .Type             = OSBOOTVIDEO_FRAMEBUFFER,
        .BytesPerScanline = (size_t)stride,
        .Height           = mode->Height,
        .Width            = mode->Width,
        .DepthBits        = 8 * __SCREEN_BYTES_PER_PIXEL,
        .Red              = { .Position = 16, .Mask = 0xFF },
        .Green            = { .Position = 8, .Mask = 0xFF },
        .Blue             = { .Position = 0, .Mask = 0xFF },
        .Alpha            = { .Position = 0, .Mask = 0 }
    };
    return FramebufferCheckMode(videoOut);
}

// Finds an image of the size of video. Returns its index or __SCREEN_NO_IMAGE.
static int
__FindImageOfSize(
    _In_ const OSBootVideoDescriptor_t* video)
{
    int index;

    usched_mtx_lock(&g_output.Lock);
    for (index = 0; index < __SCREEN_IMAGES; index++) {
        if (g_output.Images[index].State != __SCREEN_IMAGE_FREE &&
            g_output.Images[index].Video.Width == video->Width &&
            g_output.Images[index].Video.Height == video->Height) {
            break;
        }
    }
    usched_mtx_unlock(&g_output.Lock);
    return index;
}

/**
 * @brief Finds a place for a new image. Every image that is not on the screen is given
 * back first, also the one that was applied last. A new image is only made for a new
 * list of modes, and the driver does not show a state of an old list again.
 *
 * @param indexOut Receives the index of a free place.
 * @return OS_EOK, OS_EBUSY when both images are on the screen, which only lasts until
 *         the released event of the old one, or OS_EPROTOCOL when the session is
 *         lost.
 */
static oserr_t
__FindFreePlace(
    _InOut_ ScreenSession_t* session,
    _Out_   int*             indexOut)
{
    enum __ScreenImageState state;

    *indexOut = __SCREEN_NO_IMAGE;
    for (int i = 0; i < __SCREEN_IMAGES; i++) {
        usched_mtx_lock(&g_output.Lock);
        state = g_output.Images[i].State;
        usched_mtx_unlock(&g_output.Lock);

        if (state == __SCREEN_IMAGE_HIDDEN) {
            __ReleaseImage(session, i);
            if (session->Link == SCREEN_SESSION_LOST) {
                return OS_EPROTOCOL;
            }
        }
        if (state != __SCREEN_IMAGE_SHOWN) {
            *indexOut = i;
        }
    }
    return *indexOut == __SCREEN_NO_IMAGE ? OS_EBUSY : OS_EOK;
}

/**
 * @brief Gives the image for a mode: the one that has its size already, or a new
 * one.
 *
 * @param imageOut Receives the index of the image.
 * @return OS_EOK, OS_ENOTSUPPORTED when the console cannot draw in the mode,
 *         OS_EBUSY while both images are in use, OS_EOOM without memory for the
 *         image, or the error of a call.
 */
static oserr_t
__PrepareImage(
    _InOut_ ScreenSession_t*              session,
    _In_    const struct ctt_displaymode* mode,
    _Out_   int*                          imageOut)
{
    struct ctt_displayimagedescription description;
    __ScreenImage_t                    image = { .State = __SCREEN_IMAGE_HIDDEN };
    oserr_t                            status;

    status = __DescribeImage(session, mode, &description, &image.Video);
    if (status != OS_EOK) {
        return status;
    }

    *imageOut = __FindImageOfSize(&image.Video);
    if (*imageOut != __SCREEN_NO_IMAGE) {
        return OS_EOK;
    }

    status = __FindFreePlace(session, imageOut);
    if (status != OS_EOK) {
        return status;
    }
    status = ScreenSessionCreateImage(session, &description, &image.Reference, &image.Mapping);
    if (status != OS_EOK) {
        return status;
    }
    image.Pixels   = SHMBuffer(&image.Mapping);
    image.RowCalls = session->Rows;
    image.DriverId = session->DriverId;
    image.Session  = session->Reference;

    usched_mtx_lock(&g_output.Lock);
    g_output.Images[*imageOut] = image;
    usched_mtx_unlock(&g_output.Lock);
    NOTICE("syslogd: made console image %u of %ux%u", image.Reference.Slot, mode->Width, mode->Height);
    return OS_EOK;
}

/**
 * @brief Lets the job try again once the driver has room for another image.
 *
 * @param eventCount EventCount when the job began to apply.
 */
static void
__WaitForRoom(
    _In_ uint32_t eventCount)
{
    // The driver has room again when the scaler took another list, and an event tells
    // of that, as an image of the console is on the screen then. An event that came
    // since the job began may have been that one, so the job tries again at once. A
    // change of the output that came meanwhile is already NEEDED and stays so.
    usched_mtx_lock(&g_output.Lock);
    if (g_output.EventCount != eventCount) {
        g_output.Update = __SCREEN_UPDATE_NEEDED;
    } else if (g_output.Update == __SCREEN_UPDATE_NONE) {
        g_output.Update = __SCREEN_UPDATE_AFTER_EVENT;
    }
    usched_mtx_unlock(&g_output.Lock);
    NOTICE("syslogd: both console images are in use, the next one waits for an event");
}

/**
 * @brief Chooses the mode of the console and applies an image of its size. When the
 * list of modes changes meanwhile, it starts again.
 *
 * Flow:
 * 1. Clear Update first. A change that comes during the calls sets it again, and
 *    the job applies once more.
 * 2. Read the output and its modes, and choose one.
 * 3. Take the image of that size, or make it. An old image that is on the screen
 *    stays until the driver has released it.
 * 4. Apply. The answer means that the driver keeps the state. The presented event
 *    says when the image is on the screen.
 *
 * An error that the driver answers keeps the session, and the console draws on when
 * its image is still on the screen. A released event tells when it is not. The job
 * tries again only when the output changes, as nothing else makes another answer
 * likely. An image that was made for the failed try is not the applied one, so the
 * job gives it back next (__FindUnusedImage). An image that was applied before stays
 * for the next try.
 *
 * @return OS_EOK when the session goes on, also when the console could not be
 *         applied for now. Otherwise the error, and the session must be dropped.
 */
static oserr_t
__ApplyConsole(
    _InOut_ ScreenSession_t* session)
{
    struct ctt_displayobjectref reference;
    __ScreenMode_t              choice;
    oserr_t                     status = OS_ENOENT;
    uint32_t                    eventCount;
    int                         image = __SCREEN_NO_IMAGE;

    usched_mtx_lock(&g_output.Lock);
    g_output.Update = __SCREEN_UPDATE_NONE;
    eventCount      = g_output.EventCount;
    usched_mtx_unlock(&g_output.Lock);

    for (int attempt = 0; attempt < __SCREEN_APPLY_ATTEMPTS && status == OS_ENOENT; attempt++) {
        status = __ChooseMode(session, &choice);
        if (status == OS_EOK) {
            status = __PrepareImage(session, &choice.Mode, &image);
            if (status == OS_EBUSY) {
                __WaitForRoom(eventCount);
                return OS_EOK;
            }
        }

        if (status == OS_EOK) {
            usched_mtx_lock(&g_output.Lock);
            reference = g_output.Images[image].Reference;
            usched_mtx_unlock(&g_output.Lock);
            status = ScreenSessionApply(session, choice.Index, choice.ListNumber, &reference);
        }

        if (status == OS_ENOENT) {
            NOTICE("syslogd: the modes of the display changed while the console chose one");
        }
    }

    if (session->Link == SCREEN_SESSION_LOST) {
        return status;
    } else if (status != OS_EOK) {
        WARNING("syslogd: the console could not be applied: %u, trying again when the display changes", status);
        return OS_EOK;
    }

    usched_mtx_lock(&g_output.Lock);
    g_output.Current = image;
    usched_mtx_unlock(&g_output.Lock);
    NOTICE("syslogd: applied console image %u in mode %u of list %u, %ux%u at %u mHz",
           reference.Slot, choice.Index, choice.ListNumber,
           choice.Mode.Width, choice.Mode.Height, choice.Mode.RefreshRate);
    return OS_EOK;
}

/**
 * @brief Ends the use of a driver. The output waits for another one, unless deviced
 * has reported one meanwhile.
 *
 * @param reason OS_EOK when the driver was removed or replaced or the job is
 *               cancelled, otherwise the error that ended the session.
 */
static void
__DropDriver(
    _In_ const ScreenSession_t* session,
    _In_ oserr_t                reason)
{
    usched_mtx_lock(&g_output.Lock);
    if (__IsInUse(session)) {
        g_output.State    = SCREEN_OUTPUT_WAITING;
        g_output.DeviceId = UUID_INVALID;
        g_output.DriverId = UUID_INVALID;
    }
    usched_mtx_unlock(&g_output.Lock);

    if (reason != OS_EOK) {
        WARNING("syslogd: the log is not drawn on display %u anymore: %u, waiting for a display driver",
                session->DeviceId, reason);
    }
}

/**
 * @brief Keeps a console session on a driver, until the driver is not in use
 * anymore, a call cannot be sent or gets no answer, or the job is cancelled.
 */
static void
__UseDriver(
    _InOut_ ScreenSession_t* session,
    _In_    void*            cancellationToken)
{
    struct ctt_displayobjectref reference;
    enum __ScreenWork           work;
    oserr_t                     status;
    int                         image;

    status = ScreenSessionOpen(session);
    if (status != OS_EOK) {
        __DropDriver(session, status);
        return;
    }
    DEBUG("syslogd: drawing the log on display %u (driver %u)", session->DeviceId, session->DriverId);

    usched_mtx_lock(&g_output.Lock);
    g_output.Update = __SCREEN_UPDATE_NEEDED;
    usched_mtx_unlock(&g_output.Lock);
    while (status == OS_EOK) {
        work = __WaitForWork(session, cancellationToken, &image);
        if (work == __SCREEN_WORK_END) {
            break;
        } else if (work == __SCREEN_WORK_RELEASE) {
            __ReleaseImage(session, image);
        } else {
            status = __ApplyConsole(session);
        }
        if (session->Link == SCREEN_SESSION_LOST) {
            status = OS_EPROTOCOL;
        }
    }

    // The driver frees the images with the session, so only the mappings are
    // released here. That comes first: it needs no answer of the driver.
    for (image = 0; image < __SCREEN_IMAGES; image++) {
        __UnmapImage(image, &reference);
    }
    ScreenSessionClose(session);
    __DropDriver(session, status);
}

void
ScreenOutputJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    ScreenSession_t session;
    oserr_t         status;

    (void)argument;

    // Wait for drivers before asking for them, so the first one reported is taken
    // into use.
    __SetState(SCREEN_OUTPUT_WAITING);
    status = __FindDrivers();
    if (status != OS_EOK) {
        ERROR("syslogd: finding display drivers failed: %u, the log is not drawn on a display", status);
        __SetState(SCREEN_OUTPUT_STOPPED);
        return;
    }

    while (!usched_is_cancelled(cancellationToken)) {
        status = __WaitForDriver(cancellationToken, &session);
        if (status != OS_EOK) {
            break;
        }
        __UseDriver(&session, cancellationToken);
    }
    __SetState(SCREEN_OUTPUT_STOPPED);
}
