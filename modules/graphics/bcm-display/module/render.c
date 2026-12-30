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
 * bcm-display render sources: the progress records of the graphics sessions
 * that render into display images (docs/display-render-wait-design.md, R4).
 * - Attach, Read, Destroy and PresentHeld are the render source calls of
 *   display-common. It makes them with the module lock held, and they never
 *   wait.
 * - The setup job does the work that waits. Before its first search it
 *   asks deviced for its device events (sys_device_subscribe), as deviced
 *   can send events only to a client that asked. For each source it finds
 *   the graphics driver through deviced, opens the module's graphics session,
 *   asks for the record with open_progress, attaches the record token and
 *   maps the record read-only. Then it reports to display-common under the
 *   module lock.
 * - The job sends its IPC calls with the program's client (GetGrachtClient).
 *   The event loop of the module runtime (__StartGrachtServer in
 *   librt/libcrt/module.c) reads the answers and the deviced events on its
 *   own job. The setup job waits for an answer with
 *   gracht_client_await_timeout and GRACHT_AWAIT_ASYNC, which is a usched
 *   wait, so requests of the display contract are served meanwhile.
 * - Render.Lock is held only for short steps that do not wait. The setup job
 *   never holds it while it waits for an answer or takes the module lock.
 * - Every release of a mapped record tells the render wait job first
 *   (__ReleaseRecord), so the job never waits on a record that is gone.
 */

#include <ctt_graphics_service_client.h>
#include <ddk/service/request_wait.h>
#include <os/syslog.h>
#include <errno.h>
#include <gracht/link/vali.h>
#include <internal/_utils.h>
#include <os/convert/grants.h>
#include <os/handle.h>
#include <os/services/lookup.h>
#include <os/shm.h>
#include <os/time.h>
#include <stdlib.h>
#include <sys_device_service_client.h>

#include "device.h"

// The first words of every log line about a source: its image, its session
// and the graphics device it follows.
#define __SOURCE_FORMAT "bcm-display: image %u of session %u, graphics device %u: "
#define __SOURCE_ARGS(source) \
    (source)->Image.ImageSlot, (source)->Image.SessionSlot, (source)->GraphicsDeviceId

/////////////////////////////////////////////////////////////////////////////
// Helpers of the setup job.

static bool
__Stopping(
    _In_ struct BcmDisplayDevice* device)
{
    bool stopping;

    usched_mtx_lock(&device->Render.Lock);
    stopping = device->Render.State != BcmDisplaySetupRunning;
    usched_mtx_unlock(&device->Render.Lock);
    return stopping;
}

/**
 * @brief Checks before a step that waits whether the module unloads.
 * @return OS_EOK, or OS_ECANCELLED (logged) when the setup must end.
 */
static oserr_t
__CheckStopping(
    _In_ struct BcmDisplayDevice*             device,
    _In_ const struct BcmDisplayRenderSource* source,
    _In_ const char*                          step)
{
    if (!__Stopping(device)) {
        return OS_EOK;
    }
    WARNING(__SOURCE_FORMAT "the module unloads, the render source is cancelled before %s",
            __SOURCE_ARGS(source), step);
    return OS_ECANCELLED;
}

/** Computes the absolute monotonic time nanoseconds from now. */
static oserr_t
__DeadlineAfter(
    _In_  uint64_t         nanoseconds,
    _Out_ struct timespec* deadlineOut)
{
    OSTimestamp_t now;
    uint64_t      until;
    oserr_t       status;

    status = OSGetTime(OSTimeSource_MONOTONIC, &now);
    if (status != OS_EOK) {
        return status;
    }
    until = (uint64_t)now.Seconds * NSEC_PER_SEC + (uint64_t)now.Nanoseconds + nanoseconds;
    deadlineOut->tv_sec = (time_t)(until / NSEC_PER_SEC);
    deadlineOut->tv_nsec = (long)(until % NSEC_PER_SEC);
    return OS_EOK;
}

/**
 * @brief Waits for the answer to a request sent with the program's client,
 * at most BCM_DISPLAY_GRAPHICS_CALL_TIMEOUT_MS. The event loop of the module
 * runtime receives the answer on its own job.
 * @return OS_EOK when the answer can be read, OS_ETIMEOUT when it did not
 *         come in time, or OS_EPROTOCOL when the wait failed. On failure the
 *         client forgets the request, so a late answer is dropped. The
 *         caller logs the failure.
 */
static oserr_t
__AwaitAnswer(
    _In_ struct gracht_message_context* context,
    _In_ const char*                    request)
{
    int result;
    int error;

    result = gracht_client_await_timeout(GetGrachtClient(), context, GRACHT_AWAIT_ASYNC,
                                         BCM_DISPLAY_GRAPHICS_CALL_TIMEOUT_MS);
    if (result == 0) {
        return OS_EOK;
    }
    error = errno;
    RequestAbandon(context, request);
    return error == ETIMEDOUT ? OS_ETIMEOUT : OS_EPROTOCOL;
}

/**
 * @brief Asks deviced to send the module its device events, unless it was
 * asked before. deviced sends an event only to a client it knows, and this
 * request is how it gets to know the module. Without it deviced cannot send
 * the protocol_device events that answer __FindDriver.
 * @return OS_EOK when deviced was asked now or earlier, or OS_EPROTOCOL
 *         (logged) when the request could not be sent. The setup of the
 *         next source then sends it again.
 */
static oserr_t
__AskForDeviceEvents(
    _In_ struct BcmDisplayDevice*             device,
    _In_ const struct BcmDisplayRenderSource* source)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(OSServiceGetDevice());
    int                      result;

    if (device->Render.DeviceEvents == BcmDisplayDeviceEventsAsked) {
        return OS_EOK;
    }

    result = sys_device_subscribe(GetGrachtClient(), &msg.base);
    if (result != 0) {
        ERROR(__SOURCE_FORMAT "asking deviced for its device events failed: %i", __SOURCE_ARGS(source), result);
        return OS_EPROTOCOL;
    }
    device->Render.DeviceEvents = BcmDisplayDeviceEventsAsked;
    return OS_EOK;
}

/**
 * @brief Asks deviced for the drivers of the graphics protocol and waits
 * until the event that names the source's graphics device comes, at most
 * BCM_DISPLAY_GRAPHICS_LOOKUP_TIMEOUT_NS.
 * @return OS_EOK and the driver, OS_ENOENT when no driver was named in time,
 *         OS_ECANCELLED when the module unloads, or the error of the clock
 *         or of a send. Every failure is logged.
 */
static oserr_t
__FindDriver(
    _In_  struct BcmDisplayDevice*             device,
    _In_  const struct BcmDisplayRenderSource* source,
    _Out_ uuid_t*                              driverIdOut)
{
    struct vali_link_message   msg = VALI_MSG_INIT_HANDLE(OSServiceGetDevice());
    struct timespec            deadline;
    enum BcmDisplaySearchState search;
    enum BcmDisplaySetupState  setupState;
    uuid_t                     driverId;
    oserr_t                    status;
    int                        result;

    status = __AskForDeviceEvents(device, source);
    if (status != OS_EOK) {
        return status;
    }

    status = __DeadlineAfter(BCM_DISPLAY_GRAPHICS_LOOKUP_TIMEOUT_NS, &deadline);
    if (status != OS_EOK) {
        ERROR(__SOURCE_FORMAT "reading the monotonic clock failed: %u", __SOURCE_ARGS(source), status);
        return status;
    }

    // The search is noted before the question goes out, so an answer that
    // comes at once is not lost.
    usched_mtx_lock(&device->Render.Lock);
    device->Render.Search = BcmDisplaySearchWaiting;
    device->Render.SearchDeviceId = source->GraphicsDeviceId;
    device->Render.FoundDriverId = UUID_INVALID;
    usched_mtx_unlock(&device->Render.Lock);

    result = sys_device_get_devices_by_protocol(GetGrachtClient(), &msg.base, SERVICE_CTT_GRAPHICS_ID);
    if (result != 0) {
        usched_mtx_lock(&device->Render.Lock);
        device->Render.Search = BcmDisplaySearchIdle;
        usched_mtx_unlock(&device->Render.Lock);
        ERROR(__SOURCE_FORMAT "asking deviced for the graphics drivers failed: %i", __SOURCE_ARGS(source), result);
        return OS_EPROTOCOL;
    }

    usched_mtx_lock(&device->Render.Lock);
    while (device->Render.Search == BcmDisplaySearchWaiting && device->Render.State == BcmDisplaySetupRunning) {
        if (usched_cnd_timedwait(&device->Render.Changed, &device->Render.Lock, &deadline) != 0) {
            break;
        }
    }
    search = device->Render.Search;
    setupState = device->Render.State;
    driverId = device->Render.FoundDriverId;
    device->Render.Search = BcmDisplaySearchIdle;
    usched_mtx_unlock(&device->Render.Lock);

    if (search == BcmDisplaySearchFound) {
        *driverIdOut = driverId;
        return OS_EOK;
    }
    if (setupState != BcmDisplaySetupRunning) {
        WARNING(__SOURCE_FORMAT "the module unloads, the render source is cancelled while deviced is asked",
                __SOURCE_ARGS(source));
        return OS_ECANCELLED;
    }
    ERROR(__SOURCE_FORMAT "deviced named no driver for the graphics device within %llu ms",
          __SOURCE_ARGS(source), (unsigned long long)(BCM_DISPLAY_GRAPHICS_LOOKUP_TIMEOUT_NS / NSEC_PER_MSEC));
    return OS_ENOENT;
}

/**
 * @brief The entry of the session table for a graphics device: the one the
 * module already has for it, or a free one.
 * @return The entry, or NULL when the table is full.
 */
static struct BcmDisplayGraphicsSession*
__SessionEntry(
    _In_ struct BcmDisplayDevice* device,
    _In_ uuid_t                   graphicsDeviceId)
{
    struct BcmDisplayGraphicsSession* unused = NULL;

    for (uint32_t i = 0; i < BCM_DISPLAY_GRAPHICS_SESSIONS; i++) {
        struct BcmDisplayGraphicsSession* session = &device->Render.Sessions[i];

        if (session->State == BcmDisplayGraphicsSessionOpen && session->DeviceId == graphicsDeviceId) {
            return session;
        }
        if (session->State == BcmDisplayGraphicsSessionFree && unused == NULL) {
            unused = session;
        }
    }
    return unused;
}

/**
 * @brief Whether the entry holds this session of this driver already.
 */
static bool
__SameSession(
    _In_ const struct BcmDisplayGraphicsSession* session,
    _In_ uuid_t                                  driverId,
    _In_ const struct ctt_graphicssessionref*    reference)
{
    return session->State == BcmDisplayGraphicsSessionOpen && session->DriverId == driverId &&
           session->DeviceGeneration == reference->DeviceGeneration && session->Slot == reference->Slot &&
           session->Generation == reference->Generation;
}

/**
 * @brief Closes the session handle of an entry and marks the entry free. The
 * graphics service then ends the session if it is still open. A failure is
 * logged. Does nothing for a free entry.
 */
static void
__CloseSessionHandle(
    _In_ struct BcmDisplayGraphicsSession* session)
{
    oserr_t status;

    if (session->State != BcmDisplayGraphicsSessionOpen) {
        return;
    }
    session->State = BcmDisplayGraphicsSessionFree;
    status = OSHandleRelease(&session->Handle);
    if (status != OS_EOK) {
        ERROR("bcm-display: closing the handle of the session with graphics driver %u (graphics device %u) "
              "failed: %u", session->DriverId, session->DeviceId, status);
    }
}

/**
 * @brief Sends close to a graphics driver and waits for its answer. Every
 * failure is logged.
 */
static void
__CloseSession(
    _In_ uuid_t                               driverId,
    _In_ uuid_t                               graphicsDeviceId,
    _In_ const struct ctt_graphicssessionref* reference)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(driverId);
    oserr_t                  status = OS_EOK;
    int                      result;

    result = ctt_graphics_close(GetGrachtClient(), &msg.base, reference);
    if (result != 0) {
        ERROR("bcm-display: sending close to graphics driver %u (graphics device %u) failed: %i",
              driverId, graphicsDeviceId, result);
        return;
    }
    status = __AwaitAnswer(&msg.base, "graphics close");
    if (status != OS_EOK) {
        ERROR("bcm-display: graphics driver %u (graphics device %u) did not answer close: %u",
              driverId, graphicsDeviceId, status);
        return;
    }
    result = ctt_graphics_close_result(GetGrachtClient(), &msg.base, &status);
    if (result != 0) {
        ERROR("bcm-display: reading the answer to close from graphics driver %u failed: %i", driverId, result);
        return;
    }
    if (status != OS_EOK) {
        ERROR("bcm-display: graphics driver %u (graphics device %u) refused the close: %u",
              driverId, graphicsDeviceId, status);
    }
}

/**
 * @brief Imports the token of the session handle from the reply of open. A
 * session whose handle cannot be imported would stay in the graphics service
 * after the module ended, so it is closed again.
 * @return OS_EOK and the handle, or the error of the conversion or of the
 *         import (logged).
 */
static oserr_t
__ImportSessionHandle(
    _In_  const struct BcmDisplayRenderSource* source,
    _In_  uuid_t                               driverId,
    _In_  const struct ctt_graphicssessionref* reference,
    _In_  const struct sys_grant_token*        wireToken,
    _Out_ OSHandle_t*                          handleOut)
{
    GrantToken_t token;
    oserr_t      status;

    status = __FromSysGrantToken(wireToken, &token);
    if (status != OS_EOK) {
        ERROR(__SOURCE_FORMAT "converting the session token (export %u) of graphics driver %u failed: %u",
              __SOURCE_ARGS(source), wireToken->export_id, driverId, status);
        __CloseSession(driverId, source->GraphicsDeviceId, reference);
        return status;
    }
    status = OSHandleImport(&token, handleOut);
    if (status != OS_EOK) {
        ERROR(__SOURCE_FORMAT "importing the session token (export %u) of graphics driver %u failed: %u",
              __SOURCE_ARGS(source), token.ExportGlobalHandleID, driverId, status);
        __CloseSession(driverId, source->GraphicsDeviceId, reference);
        return status;
    }
    return OS_EOK;
}

/**
 * @brief Opens the module's graphics session with the graphics device. The
 * service gives each caller one session and answers a repeated open with the
 * same session, so this also finds the session of an earlier attach. After
 * a restart of the service it opens a new one.
 * open also returns the token of the session handle. A new session needs its
 * import, and the handle of an earlier session of the device is closed
 * first. A repeated open returns the token that was imported already, so it
 * is not looked at.
 * @return OS_EOK and the session, or the first error (logged).
 */
static oserr_t
__OpenSession(
    _In_  struct BcmDisplayDevice*             device,
    _In_  const struct BcmDisplayRenderSource* source,
    _In_  uuid_t                               driverId,
    _Out_ struct BcmDisplayGraphicsSession**   sessionOut)
{
    struct vali_link_message          msg = VALI_MSG_INIT_HANDLE(driverId);
    struct ctt_graphicssessionref     reference = { 0 };
    struct sys_grant_token            handleToken = { 0 };
    struct BcmDisplayGraphicsSession* session;
    oserr_t                           status = OS_EOK;
    int                               result;

    session = __SessionEntry(device, source->GraphicsDeviceId);
    if (session == NULL) {
        ERROR(__SOURCE_FORMAT "the module already has graphics sessions with %u other graphics devices",
              __SOURCE_ARGS(source), BCM_DISPLAY_GRAPHICS_SESSIONS);
        return OS_EBUSY;
    }

    result = ctt_graphics_open(GetGrachtClient(), &msg.base, source->GraphicsDeviceId,
                               BCM_DISPLAY_GRAPHICS_VERSION, BCM_DISPLAY_GRAPHICS_FEATURE_PROGRESS);
    if (result != 0) {
        ERROR(__SOURCE_FORMAT "sending open to graphics driver %u failed: %i", __SOURCE_ARGS(source), driverId,
              result);
        return OS_EPROTOCOL;
    }
    status = __AwaitAnswer(&msg.base, "graphics open");
    if (status != OS_EOK) {
        ERROR(__SOURCE_FORMAT "graphics driver %u did not answer open: %u", __SOURCE_ARGS(source), driverId, status);
        return status;
    }
    result = ctt_graphics_open_result(GetGrachtClient(), &msg.base, &status, &reference, &handleToken);
    if (result != 0) {
        ERROR(__SOURCE_FORMAT "reading the answer to open failed: %i", __SOURCE_ARGS(source), result);
        return OS_EPROTOCOL;
    }
    if (status != OS_EOK) {
        ERROR(__SOURCE_FORMAT "graphics driver %u refused the session: %u", __SOURCE_ARGS(source), driverId, status);
        return status;
    }

    if (__SameSession(session, driverId, &reference)) {
        *sessionOut = session;
        return OS_EOK;
    }
    __CloseSessionHandle(session);
    status = __ImportSessionHandle(source, driverId, &reference, &handleToken, &session->Handle);
    if (status != OS_EOK) {
        return status;
    }

    session->State = BcmDisplayGraphicsSessionOpen;
    session->DeviceId = source->GraphicsDeviceId;
    session->DriverId = driverId;
    session->DeviceGeneration = reference.DeviceGeneration;
    session->Slot = reference.Slot;
    session->Generation = reference.Generation;
    *sessionOut = session;
    return OS_EOK;
}

/**
 * @brief Asks the graphics service for the progress record of the session
 * that imported the image's shared token (open_progress).
 * @return OS_EOK with the record token and the generation of the importing
 *         session, or the first error (logged). OS_ENOENT from the service
 *         means that no session imported the token.
 */
static oserr_t
__OpenProgress(
    _In_  const struct BcmDisplayRenderSource*   source,
    _In_  const struct BcmDisplayGraphicsSession* session,
    _Out_ struct sys_grant_token*                recordOut,
    _Out_ uint64_t*                              generationOut)
{
    struct vali_link_message      msg = VALI_MSG_INIT_HANDLE(session->DriverId);
    struct ctt_graphicssessionref reference = {
        .DeviceGeneration = session->DeviceGeneration,
        .Slot = session->Slot,
        .Generation = session->Generation
    };
    struct sys_grant_token        imageToken = { 0 };
    uint64_t                      generation = 0;
    oserr_t                       status = OS_EOK;
    int                           result;

    status = __ToSysGrantToken(&source->SharedToken, &imageToken);
    if (status != OS_EOK) {
        ERROR(__SOURCE_FORMAT "converting the shared token of the image failed: %u", __SOURCE_ARGS(source), status);
        return status;
    }

    result = ctt_graphics_open_progress(GetGrachtClient(), &msg.base, &reference, &imageToken);
    if (result != 0) {
        ERROR(__SOURCE_FORMAT "sending open_progress to graphics driver %u failed: %i", __SOURCE_ARGS(source),
              session->DriverId, result);
        return OS_EPROTOCOL;
    }
    status = __AwaitAnswer(&msg.base, "graphics open_progress");
    if (status != OS_EOK) {
        ERROR(__SOURCE_FORMAT "graphics driver %u did not answer open_progress: %u", __SOURCE_ARGS(source),
              session->DriverId, status);
        return status;
    }
    result = ctt_graphics_open_progress_result(GetGrachtClient(), &msg.base, &status, recordOut, &generation);
    if (result != 0) {
        ERROR(__SOURCE_FORMAT "reading the answer to open_progress failed: %i", __SOURCE_ARGS(source), result);
        return OS_EPROTOCOL;
    }
    if (status != OS_EOK) {
        ERROR(__SOURCE_FORMAT "graphics driver %u gave no progress record for the image (export %u): %u",
              __SOURCE_ARGS(source), session->DriverId, source->SharedToken.ExportGlobalHandleID, status);
        return status;
    }

    // The service counts session generations from one, so zero would make
    // every later reading look like another session.
    if (generation == 0) {
        ERROR(__SOURCE_FORMAT "graphics driver %u named session generation 0 for the record",
              __SOURCE_ARGS(source), session->DriverId);
        return OS_EPROTOCOL;
    }
    *generationOut = generation;
    return OS_EOK;
}

/**
 * @brief Releases the attachment of the record token, which also removes
 * the mapping. The render wait job must not wait on a record that is gone,
 * so it is told first (BcmDisplayRenderWaitForget), while the record is
 * still mapped. A failure is logged and leaves the attachment behind, as
 * nothing can retry it.
 */
static void
__ReleaseRecord(
    _In_ struct BcmDisplayDevice*       device,
    _In_ struct BcmDisplayRenderSource* source)
{
    oserr_t status;

    if (source->Record != NULL) {
        BcmDisplayRenderWaitForget(device, source);
    }
    source->Record = NULL;
    status = SHMRelease(&source->RecordHandle);
    if (status != OS_EOK) {
        ERROR(__SOURCE_FORMAT "releasing the progress record failed: %u, its mapping stays",
              __SOURCE_ARGS(source), status);
    }
}

/**
 * @brief Attaches the record token, maps the record read-only and checks
 * its layout version and its session generation.
 * @return OS_EOK with Record set, or the first error (logged) with nothing
 *         left attached.
 */
static oserr_t
__MapRecord(
    _In_    struct BcmDisplayDevice*       device,
    _InOut_ struct BcmDisplayRenderSource* source,
    _In_    const struct sys_grant_token*  wireRecord,
    _In_    uint64_t                       generation)
{
    const GraphicsProgressRecord_t* record;
    GrantToken_t                    token;
    oserr_t                         status;

    status = __FromSysGrantToken(wireRecord, &token);
    if (status != OS_EOK) {
        ERROR(__SOURCE_FORMAT "converting the record token failed: %u", __SOURCE_ARGS(source), status);
        return status;
    }
    if (token.Options.Data.SHM.Length < sizeof(GraphicsProgressRecord_t)) {
        ERROR(__SOURCE_FORMAT "the record token covers %u bytes, the record has %u",
              __SOURCE_ARGS(source), token.Options.Data.SHM.Length, (uint32_t)sizeof(GraphicsProgressRecord_t));
        return OS_EINVALPARAMS;
    }

    status = SHMAttachToken(&token, &source->RecordHandle);
    if (status != OS_EOK) {
        ERROR(__SOURCE_FORMAT "attaching the record token (export %u) failed: %u", __SOURCE_ARGS(source),
              token.ExportGlobalHandleID, status);
        return status;
    }
    status = SHMMap(&source->RecordHandle, 0, sizeof(GraphicsProgressRecord_t), SHM_ACCESS_READ);
    if (status != OS_EOK) {
        ERROR(__SOURCE_FORMAT "mapping the progress record failed: %u", __SOURCE_ARGS(source), status);
        __ReleaseRecord(device, source);
        return status;
    }
    record = SHMBuffer(&source->RecordHandle);
    if (record == NULL) {
        ERROR(__SOURCE_FORMAT "the progress record has no address after the mapping", __SOURCE_ARGS(source));
        __ReleaseRecord(device, source);
        return OS_EUNKNOWN;
    }

    // The service sets both before it hands out a token and never changes
    // them, so a record that fails here can never be read.
    if (record->Version != GRAPHICS_PROGRESS_RECORD_VERSION) {
        ERROR(__SOURCE_FORMAT "the progress record has layout version %u, the module reads version %u",
              __SOURCE_ARGS(source), record->Version, GRAPHICS_PROGRESS_RECORD_VERSION);
        __ReleaseRecord(device, source);
        return OS_ENOTSUPPORTED;
    }
    if (record->SessionGeneration != generation) {
        ERROR(__SOURCE_FORMAT "the progress record follows session generation %llu, open_progress named %llu",
              __SOURCE_ARGS(source), (unsigned long long)record->SessionGeneration, (unsigned long long)generation);
        __ReleaseRecord(device, source);
        return OS_EPROTOCOL;
    }
    source->Record = record;
    source->SessionGeneration = generation;
    return OS_EOK;
}

/**
 * @brief Runs every step of the setup of one source, and checks before each
 * step that waits whether the module unloads.
 * @return OS_EOK with the record mapped, or the first error (logged).
 */
static oserr_t
__SetUp(
    _In_ struct BcmDisplayDevice*       device,
    _In_ struct BcmDisplayRenderSource* source)
{
    struct BcmDisplayGraphicsSession* session = NULL;
    struct sys_grant_token            wireRecord = { 0 };
    uint64_t                          generation = 0;
    uuid_t                            driverId = UUID_INVALID;
    oserr_t                           status;

    status = __CheckStopping(device, source, "the driver search");
    if (status != OS_EOK) {
        return status;
    }
    status = __FindDriver(device, source, &driverId);
    if (status != OS_EOK) {
        return status;
    }

    status = __CheckStopping(device, source, "the graphics session opens");
    if (status != OS_EOK) {
        return status;
    }
    status = __OpenSession(device, source, driverId, &session);
    if (status != OS_EOK) {
        return status;
    }

    status = __CheckStopping(device, source, "open_progress");
    if (status != OS_EOK) {
        return status;
    }
    status = __OpenProgress(source, session, &wireRecord, &generation);
    if (status != OS_EOK) {
        return status;
    }
    return __MapRecord(device, source, &wireRecord, generation);
}

/**
 * @brief Reports the end of a setup to display-common under the module
 * lock. On success display-common holds the source from then on, and ends
 * it with Destroy, at once when the image is gone. On failure the source is
 * freed here.
 */
static void
__Report(
    _In_ struct BcmDisplayDevice*       device,
    _In_ struct BcmDisplayRenderSource* source,
    _In_ oserr_t                        status)
{
    struct DisplayImageKey key = source->Image;
    uuid_t                 graphicsDeviceId = source->GraphicsDeviceId;
    uint64_t               generation = source->SessionGeneration;
    oserr_t                result;

    usched_mtx_lock(device->ModuleLock);
    if (device->Display == NULL) {
        usched_mtx_unlock(device->ModuleLock);
        WARNING(__SOURCE_FORMAT "the display service has stopped, the render source is dropped",
                __SOURCE_ARGS(source));
        if (source->Record != NULL) {
            __ReleaseRecord(device, source);
        }
        free(source);
        return;
    }

    if (status != OS_EOK) {
        result = DisplayServiceRenderSourceDone(device->Display, &key, NULL, 0, status);
        usched_mtx_unlock(device->ModuleLock);
        free(source);
        if (result != OS_EOK) {
            WARNING("bcm-display: image %u of session %u, graphics device %u: the failed attach was not taken: %u",
                    key.ImageSlot, key.SessionSlot, graphicsDeviceId, result);
        }
        return;
    }

    source->State = BcmDisplaySourceReady;
    result = DisplayServiceRenderSourceDone(device->Display, &key, source, generation, OS_EOK);
    usched_mtx_unlock(device->ModuleLock);

    // The source may be freed by now, so only the copies are used below.
    if (result != OS_EOK) {
        WARNING("bcm-display: image %u of session %u, graphics device %u: the image was gone, "
                "its render source was ended: %u", key.ImageSlot, key.SessionSlot, graphicsDeviceId, result);
        return;
    }
    NOTICE("bcm-display: image %u of session %u follows the progress record of graphics device %u "
           "(session generation %llu)", key.ImageSlot, key.SessionSlot, graphicsDeviceId,
           (unsigned long long)generation);
}

/////////////////////////////////////////////////////////////////////////////
// The setup job.

void
BcmDisplayRenderInitialize(
    _In_ struct BcmDisplayDevice* device)
{
    usched_mtx_init(&device->Render.Lock, USCHED_MUTEX_PLAIN);
    usched_cnd_init(&device->Render.Changed);
    device->Render.State = BcmDisplaySetupRunning;
    device->Render.QueueHead = NULL;
    device->Render.QueueTail = NULL;
    device->Render.Search = BcmDisplaySearchIdle;
    device->Render.SearchDeviceId = UUID_INVALID;
    device->Render.FoundDriverId = UUID_INVALID;
    device->Render.DeviceEvents = BcmDisplayDeviceEventsNotAsked;
}

bool
BcmDisplayRenderSetupNext(
    _In_ struct BcmDisplayDevice* device)
{
    struct BcmDisplayRenderSource* source;
    oserr_t                        status;

    usched_mtx_lock(&device->Render.Lock);
    source = device->Render.QueueHead;
    if (source != NULL) {
        device->Render.QueueHead = source->Next;
        if (device->Render.QueueHead == NULL) {
            device->Render.QueueTail = NULL;
        }
        source->Next = NULL;
        source->State = BcmDisplaySourceSettingUp;
    }
    usched_mtx_unlock(&device->Render.Lock);
    if (source == NULL) {
        return false;
    }

    status = __SetUp(device, source);
    __Report(device, source, status);
    return true;
}

void
BcmDisplayRenderSetupJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    struct BcmDisplayDevice* device = argument;
    bool                     done;

    // The unload ends the job with BcmDisplayRenderStop, which also lets the
    // job report the sources still queued.
    (void)cancellationToken;
    for (;;) {
        usched_mtx_lock(&device->Render.Lock);
        while (device->Render.QueueHead == NULL && device->Render.State == BcmDisplaySetupRunning) {
            usched_cnd_wait(&device->Render.Changed, &device->Render.Lock);
        }
        done = device->Render.QueueHead == NULL;
        usched_mtx_unlock(&device->Render.Lock);
        if (done) {
            return;
        }
        (void)BcmDisplayRenderSetupNext(device);
    }
}

void
BcmDisplayRenderDeviceFound(
    _In_ struct BcmDisplayDevice* device,
    _In_ uuid_t                   deviceId,
    _In_ uuid_t                   driverId,
    _In_ uint16_t                 protocolId)
{
    if (protocolId != SERVICE_CTT_GRAPHICS_ID) {
        return;
    }

    // An answer for another device, or one that comes after the search gave
    // up, is not wanted.
    usched_mtx_lock(&device->Render.Lock);
    if (device->Render.Search == BcmDisplaySearchWaiting && device->Render.SearchDeviceId == deviceId) {
        device->Render.FoundDriverId = driverId;
        device->Render.Search = BcmDisplaySearchFound;
        usched_cnd_notify_all(&device->Render.Changed);
    }
    usched_mtx_unlock(&device->Render.Lock);
}

void
BcmDisplayRenderStop(
    _In_ struct BcmDisplayDevice* device)
{
    usched_mtx_lock(&device->Render.Lock);
    device->Render.State = BcmDisplaySetupStopping;
    usched_cnd_notify_all(&device->Render.Changed);
    usched_mtx_unlock(&device->Render.Lock);
}

void
BcmDisplayRenderCloseSessions(
    _In_ struct BcmDisplayDevice* device)
{
    for (uint32_t i = 0; i < BCM_DISPLAY_GRAPHICS_SESSIONS; i++) {
        struct BcmDisplayGraphicsSession* session = &device->Render.Sessions[i];
        struct ctt_graphicssessionref     reference;

        if (session->State != BcmDisplayGraphicsSessionOpen) {
            continue;
        }
        reference = (struct ctt_graphicssessionref) {
            .DeviceGeneration = session->DeviceGeneration,
            .Slot = session->Slot,
            .Generation = session->Generation
        };

        // The module does not come back, so the entry is forgotten either
        // way. The service revokes the record tokens of the session, and
        // the mappings the module made stay valid until they are released.
        // The handle goes after the close. After a failed close its end
        // tells the service to end the session.
        __CloseSession(session->DriverId, session->DeviceId, &reference);
        __CloseSessionHandle(session);
    }
}

/////////////////////////////////////////////////////////////////////////////
// The render source calls of display-common.

static oserr_t
__Attach(
    _In_ void*                                    context,
    _In_ const struct DisplayRenderSourceRequest* request)
{
    struct BcmDisplayDevice*       device = context;
    struct BcmDisplayRenderSource* source;

    source = calloc(1, sizeof(*source));
    if (source == NULL) {
        ERROR("bcm-display: image %u of session %u, graphics device %u: no memory for the render source",
              request->Image.ImageSlot, request->Image.SessionSlot, request->GraphicsDeviceId);
        return OS_EOOM;
    }
    source->State = BcmDisplaySourceQueued;
    source->Image = request->Image;
    source->GraphicsDeviceId = request->GraphicsDeviceId;
    source->SharedToken = request->SharedToken;

    // Only the setup job calls the graphics service and deviced, as this
    // call runs in a request and must not wait.
    usched_mtx_lock(&device->Render.Lock);
    if (device->Render.State != BcmDisplaySetupRunning) {
        usched_mtx_unlock(&device->Render.Lock);
        WARNING(__SOURCE_FORMAT "the module unloads, the render source is refused", __SOURCE_ARGS(source));
        free(source);
        return OS_ECANCELLED;
    }
    if (device->Render.QueueTail == NULL) {
        device->Render.QueueHead = source;
    } else {
        device->Render.QueueTail->Next = source;
    }
    device->Render.QueueTail = source;
    usched_cnd_notify_all(&device->Render.Changed);
    usched_mtx_unlock(&device->Render.Lock);
    return OS_EOK;
}

static void
__Read(
    _In_  void*                         context,
    _In_  void*                         sourceContext,
    _Out_ struct DisplayRenderProgress* progressOut)
{
    const struct BcmDisplayRenderSource* source = sourceContext;
    const GraphicsProgressRecord_t*      record = source->Record;

    (void)context;

    // The setup checked the version, and the service never changes it. A
    // record that changed it is broken: the reading names generation zero,
    // which no attach reported, so display-common ends the source and gives
    // its held presents (the generation rule of the render wait design).
    if (record->Version != GRAPHICS_PROGRESS_RECORD_VERSION) {
        ERROR(__SOURCE_FORMAT "the progress record changed to layout version %u, the source is broken",
              __SOURCE_ARGS(source), record->Version);
        *progressOut = (struct DisplayRenderProgress) { 0 };
        return;
    }

    // Changes first, with acquire order: every value the service stored
    // before it counted a change is then seen as well.
    progressOut->Changes = atomic_load_explicit(&record->Changes, memory_order_acquire);
    progressOut->State = atomic_load_explicit(&record->State, memory_order_acquire);
    progressOut->SessionGeneration = record->SessionGeneration;
    progressOut->AcceptedThrough = atomic_load_explicit(&record->AcceptedThrough, memory_order_acquire);
    progressOut->EndedThrough = atomic_load_explicit(&record->EndedThrough, memory_order_acquire);
}

static void
__Destroy(
    _In_ void* context,
    _In_ void* sourceContext)
{
    struct BcmDisplayDevice*       device = context;
    struct BcmDisplayRenderSource* source = sourceContext;

    __ReleaseRecord(device, source);
    free(source);
}

static void
__PresentHeld(
    _In_ void* context)
{
    struct BcmDisplayDevice* device = context;

    // The worker checks the held present on its next run. Its step starts
    // the render wait job, which wakes it again when the present's record
    // changes or its deadline passes (render_wait.c).
    if (device->WakeWorker != NULL) {
        device->WakeWorker();
    }
}

static const struct DisplayRenderSourceOps g_renderSourceOps = {
    .Attach = __Attach,
    .Read = __Read,
    .Destroy = __Destroy,
    .PresentHeld = __PresentHeld
};

const struct DisplayRenderSourceOps*
BcmDisplayRenderSourceOps(void)
{
    return &g_renderSourceOps;
}
