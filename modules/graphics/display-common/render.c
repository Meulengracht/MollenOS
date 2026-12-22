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
 * Display render sources and held presents
 * - attach_render_source, present_rendered, and the reports of the module
 *   that finish them (docs/display-render-wait-design.md, R4 to R7).
 * - A render source is the progress record of the graphics session that
 *   imported an image. The module maps it and reads it for display-common
 *   through struct DisplayRenderSourceOps. display-common makes no OS call
 *   and gets the time from the module.
 * - No request waits. present_rendered either gives the list to the backend
 *   at once, or holds it and answers. The module's worker calls
 *   DisplayServiceRenderProgress, which gives a held present to the backend
 *   when its jobs ended, when they may never end, or after the deadline.
 */

#include <os/syslog.h>
#include "private.h"

// The reasons the warning of rule R7 gives for an image shown before its
// jobs ended.
#define __NEVER_ENDS      "the graphics session is not open, so its jobs may never end"
#define __DEADLINE_PASSED "the jobs did not end within 2 seconds"

/** The number of a session in log lines, as in its reference. */
static uint32_t
__SessionNumber(
    _In_ const struct DisplayService*     service,
    _In_ const struct DisplaySessionSlot* session)
{
    return (uint32_t)(session - service->Sessions) + 1;
}

/** The number of an image in log lines, as in its reference. */
static uint32_t
__ImageNumber(
    _In_ const struct DisplaySessionSlot* session,
    _In_ const struct DisplayImageSlot*   image)
{
    return (uint32_t)(image - session->Images) + 1;
}

/**
 * @brief Tells whether a session may use the wait on rendering.
 * @return OS_EOK, or OS_ENOTSUPPORTED when the backend has no render source
 *         calls or the session was opened with a version before 2.
 */
static oserr_t
__CheckRenderWait(
    _In_ const struct DisplayService*     service,
    _In_ const struct DisplaySessionSlot* session)
{
    if (service->Backend.RenderSources == NULL) {
        return OS_ENOTSUPPORTED;
    }
    if (session->Version < DISPLAY_RENDER_WAIT_VERSION) {
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

oserr_t
DisplayRenderSourceAttach(
    _In_ struct DisplayService*          service,
    _In_ const struct DisplayCaller*     caller,
    _In_ const struct DisplaySessionRef* sessionRef,
    _In_ const struct DisplayObjectRef*  imageRef,
    _In_ uuid_t                          graphicsDeviceId)
{
    struct DisplaySessionSlot*        session;
    struct DisplayImageSlot*          image;
    struct DisplayRenderSourceRequest request;
    oserr_t                           status;

    status = DisplayFindControlSession(service, caller, sessionRef, &session);
    if (status != OS_EOK) {
        return status;
    }
    status = __CheckRenderWait(service, session);
    if (status != OS_EOK) {
        return status;
    }
    status = DisplayFindImage(service, session, imageRef, &image);
    if (status != OS_EOK) {
        return status;
    }

    // The graphics service finds the importing session by the shared token,
    // so an image that was never shared cannot have been imported.
    if (graphicsDeviceId == UUID_INVALID || image->Share != DisplayImageShared) {
        return OS_EINVALPARAMS;
    }

    // One attach per image. A repeat for the same device is answered without
    // a second Attach, so a lost answer costs nothing. After a failure the
    // image may be attached again, to any device.
    if (image->Render.State == DisplayRenderSourceAttaching || image->Render.State == DisplayRenderSourceReady) {
        if (image->Render.GraphicsDeviceId != graphicsDeviceId) {
            return OS_EPROTOCOL;
        }
        return OS_EOK;
    }

    request.Image.SessionSlot = __SessionNumber(service, session);
    request.Image.ImageSlot = __ImageNumber(session, image);
    request.Image.Generation = image->Generation;
    request.GraphicsDeviceId = graphicsDeviceId;
    request.SharedToken = image->SharedToken;
    status = service->Backend.RenderSources->Attach(service->Backend.Device, &request);
    if (status != OS_EOK) {
        ERROR("display: starting the render source of image %u of session %u for graphics device %u failed: %u",
              request.Image.ImageSlot, request.Image.SessionSlot, graphicsDeviceId, status);
        return status;
    }
    image->Render.State = DisplayRenderSourceAttaching;
    image->Render.GraphicsDeviceId = graphicsDeviceId;
    image->Render.Source = NULL;
    image->Render.SessionGeneration = 0;
    return OS_EOK;
}

/**
 * @brief Finds the image an attach was started for.
 * @return The image when its session is open, the image is held, has the
 *         generation of the key and waits for the result of an attach.
 *         Otherwise NULL.
 */
static struct DisplayImageSlot*
__FindAttachingImage(
    _In_  struct DisplayService*        service,
    _In_  const struct DisplayImageKey* key,
    _Out_ struct DisplaySessionSlot**   sessionOut)
{
    struct DisplaySessionSlot* session;
    struct DisplayImageSlot*   image;

    if (!key->SessionSlot || key->SessionSlot > service->Info.MaxSessions) {
        return NULL;
    }
    session = &service->Sessions[key->SessionSlot - 1];
    if (session->State != DisplaySessionStateOpen) {
        return NULL;
    }
    if (!key->ImageSlot || key->ImageSlot > service->Info.MaxImagesPerSession) {
        return NULL;
    }
    image = &session->Images[key->ImageSlot - 1];
    if (image->State != DisplayImageHeld || image->Generation != key->Generation) {
        return NULL;
    }
    if (image->Render.State != DisplayRenderSourceAttaching) {
        return NULL;
    }
    *sessionOut = session;
    return image;
}

oserr_t
DisplayServiceRenderSourceDone(
    _In_ struct DisplayService*        service,
    _In_ const struct DisplayImageKey* key,
    _In_ void*                         source,
    _In_ uint64_t                      sessionGeneration,
    _In_ oserr_t                       status)
{
    struct DisplaySessionSlot* session;
    struct DisplayImageSlot*   image;
    struct DisplayObjectRef    reference;

    if (service->Backend.RenderSources == NULL) {
        ERROR("display: a render source was reported, but the backend has no render source calls");
        return OS_ENOENT;
    }

    // The image may have been released, or its session closed, while the
    // module worked. Nobody waits for the result then, and a source that
    // came with it must not stay mapped.
    image = __FindAttachingImage(service, key, &session);
    if (image == NULL) {
        WARNING("display: the render source of image %u of session %u came after the image was gone",
                key->ImageSlot, key->SessionSlot);
        if (source != NULL) {
            service->Backend.RenderSources->Destroy(service->Backend.Device, source);
        }
        return OS_ENOENT;
    }

    // A success must come with a source, and a failure must not keep one.
    if (status == OS_EOK && source == NULL) {
        ERROR("display: the module reported a render source for image %u of session %u without a source",
              key->ImageSlot, key->SessionSlot);
        status = OS_EUNKNOWN;
    }
    if (status != OS_EOK && source != NULL) {
        service->Backend.RenderSources->Destroy(service->Backend.Device, source);
    }

    DisplayImageReference(session, image, &reference);
    if (status != OS_EOK) {
        WARNING("display: the render source of image %u of session %u could not be attached: %u",
                key->ImageSlot, key->SessionSlot, status);
        image->Render.State = DisplayRenderSourceFailed;
        service->Events.RenderSourceReady(session->Caller.Endpoint, &reference, status);
        return OS_EOK;
    }
    image->Render.State = DisplayRenderSourceReady;
    image->Render.Source = source;
    image->Render.SessionGeneration = sessionGeneration;
    service->Events.RenderSourceReady(session->Caller.Endpoint, &reference, OS_EOK);
    return OS_EOK;
}

/**
 * @brief Marks the render source of an image as failed because a reading
 * reported another session generation than the attach. The source no
 * longer tells about the jobs of the image, so every held present of the
 * image is given to the backend at once, and the source is destroyed.
 * @return OS_EOK, or the first error of the backend's Present.
 */
static oserr_t
__FailSource(
    _In_ struct DisplayService*              service,
    _In_ struct DisplaySessionSlot*          session,
    _In_ struct DisplayImageSlot*            image,
    _In_ const struct DisplayRenderProgress* progress)
{
    struct DisplayList* held;
    oserr_t             firstError = OS_EOK;
    oserr_t             status;
    uint32_t            i;

    ERROR("display: the render source of image %u of session %u reports graphics session generation %llu, "
          "expected %llu, the source is dropped",
          __ImageNumber(session, image), __SessionNumber(service, session),
          (unsigned long long)progress->SessionGeneration,
          (unsigned long long)image->Render.SessionGeneration);

    // The state changes first, so no other present can start to wait on the
    // source while its held presents are given.
    image->Render.State = DisplayRenderSourceFailed;
    for (i = 0; i < service->Info.OutputCount; i++) {
        held = DisplayHeldList(&service->Outputs[i]);
        if (held == NULL || held->Image != image) {
            continue;
        }
        status = DisplayGiveHeldList(service, i);
        if (status != OS_EOK && firstError == OS_EOK) {
            firstError = status;
        }
    }

    // A refused present may have ended the last use of a released image,
    // which ended the source with the storage.
    if (image->Render.Source != NULL) {
        service->Backend.RenderSources->Destroy(service->Backend.Device, image->Render.Source);
        image->Render.Source = NULL;
    }
    return firstError;
}

/**
 * @brief Logs that an image is shown before its jobs ended (rule R7 of the
 * render wait design). Only the first time for each image, so a client
 * whose jobs keep running does not flood the log.
 */
static void
__WarnShownEarly(
    _In_ struct DisplayService*              service,
    _In_ struct DisplaySessionSlot*          session,
    _In_ struct DisplayImageSlot*            image,
    _In_ uint32_t                            output,
    _In_ uint64_t                            renderPoint,
    _In_ const struct DisplayRenderProgress* progress,
    _In_ const char*                         reason)
{
    if (image->Render.Warning == DisplayRenderWarned) {
        return;
    }
    WARNING("display: image %u of session %u is shown on output %u before job %llu ended "
            "(ended through %llu, state %u): %s",
            __ImageNumber(session, image), __SessionNumber(service, session), output,
            (unsigned long long)renderPoint, (unsigned long long)progress->EndedThrough,
            progress->State, reason);
    image->Render.Warning = DisplayRenderWarned;
}

oserr_t
DisplayImagePresentRendered(
    _In_ struct DisplayService*          service,
    _In_ const struct DisplayCaller*     caller,
    _In_ const struct DisplaySessionRef* sessionRef,
    _In_ uint32_t                        output,
    _In_ const struct DisplayObjectRef*  imageRef,
    _In_ uint64_t                        requestId,
    _In_ uint64_t                        renderPoint)
{
    struct DisplaySessionSlot*   session;
    struct DisplayImageSlot*     image;
    struct DisplayList           list;
    struct DisplayRenderProgress progress;
    oserr_t                      status;

    status = DisplayFindControlSession(service, caller, sessionRef, &session);
    if (status != OS_EOK) {
        return status;
    }
    status = __CheckRenderWait(service, session);
    if (status != OS_EOK) {
        return status;
    }
    if (!requestId) {
        return OS_EINVALPARAMS;
    }

    // A repeat is answered before the other checks, as present does. A held
    // present counts as done, so its repeat answers EOK too.
    if (requestId <= session->LastPresent.RequestId) {
        return DisplayRepeatPresent(session, output, imageRef, requestId, renderPoint);
    }
    status = DisplayPresentCheck(service, session, output, imageRef, &list);
    if (status != OS_EOK) {
        return status;
    }

    // Render point zero waits for nothing, so it needs no render source.
    if (renderPoint == 0) {
        return DisplayPresentGive(service, output, &list, imageRef, requestId, 0);
    }
    image = list.Image;
    if (image->Render.State == DisplayRenderSourceAttaching) {
        return OS_EBUSY;
    }
    if (image->Render.State != DisplayRenderSourceReady) {
        return OS_ENOTSUPPORTED;
    }

    service->Backend.RenderSources->Read(service->Backend.Device, image->Render.Source, &progress);
    if (progress.SessionGeneration != image->Render.SessionGeneration) {
        // __FailSource logs, and a refused held present is logged where the
        // backend refused it. The answer is that the image has no source.
        (void)__FailSource(service, session, image, &progress);
        return OS_ENOTSUPPORTED;
    }

    // EndedThrough is checked first. The service stores AcceptedThrough
    // before EndedThrough, so a point at or below EndedThrough was accepted
    // even when the reading of AcceptedThrough is older.
    if (renderPoint <= progress.EndedThrough) {
        return DisplayPresentGive(service, output, &list, imageRef, requestId, renderPoint);
    }

    // A client must not make the display wait for a job that does not exist.
    if (renderPoint > progress.AcceptedThrough) {
        return OS_EINVALPARAMS;
    }

    // A closed session has ended all of its jobs, so a point above
    // EndedThrough will never be reached. A stopped service may never end
    // them. Any other state is not known, and counts the same. Holding the
    // present would only wait for the deadline.
    if (progress.State != DisplayRenderSessionOpen) {
        __WarnShownEarly(service, session, image, output, renderPoint, &progress, __NEVER_ENDS);
        return DisplayPresentGive(service, output, &list, imageRef, requestId, renderPoint);
    }

    // The jobs still run. The present is held and answered, and the worker
    // checks it on each call of DisplayServiceRenderProgress. The module
    // learns of the hold here, so its worker makes the first check soon.
    DisplayPresentHold(service, output, &list, imageRef, requestId, renderPoint, progress.Changes);
    service->Backend.RenderSources->PresentHeld(service->Backend.Device);
    return OS_EOK;
}


/**
 * @brief Checks the held present of one output.
 * @return OS_EOK, or the backend error when the present was given and the
 *         backend refused it.
 */
static oserr_t
__CheckHeldList(
    _In_ struct DisplayService* service,
    _In_ uint32_t               output,
    _In_ struct DisplayList*    held,
    _In_ uint64_t               now)
{
    struct DisplayImageSlot*     image = held->Image;
    struct DisplayRenderProgress progress;

    service->Backend.RenderSources->Read(service->Backend.Device, image->Render.Source, &progress);
    if (progress.SessionGeneration != image->Render.SessionGeneration) {
        return __FailSource(service, held->Session, image, &progress);
    }
    held->Changes = progress.Changes;

    // The normal case: every job up to the point has ended. A failed job has
    // ended too.
    if (held->RenderPoint <= progress.EndedThrough) {
        return DisplayGiveHeldList(service, output);
    }

    // The same rule as in DisplayImagePresentRendered: a session that is no
    // longer open ends no more jobs.
    if (progress.State != DisplayRenderSessionOpen) {
        __WarnShownEarly(service, held->Session, image, output, held->RenderPoint, &progress, __NEVER_ENDS);
        return DisplayGiveHeldList(service, output);
    }

    // The deadline counts from the first check, because display-common only
    // learns the time here.
    if (held->Deadline == 0) {
        held->Deadline = now + DISPLAY_RENDER_DEADLINE_NS;
        return OS_EOK;
    }
    if (now >= held->Deadline) {
        __WarnShownEarly(service, held->Session, image, output, held->RenderPoint, &progress, __DEADLINE_PASSED);
        return DisplayGiveHeldList(service, output);
    }
    return OS_EOK;
}

oserr_t
DisplayServiceRenderProgress(
    _In_ struct DisplayService* service,
    _In_ uint64_t               now)
{
    struct DisplayList* held;
    oserr_t             firstError = OS_EOK;
    oserr_t             status;
    uint32_t            i;

    if (service->Backend.RenderSources == NULL) {
        return OS_EOK;
    }

    // A held present always has a ready source: __FailSource gives every
    // held present of an image before its source goes, and the storage, which
    // ends the source, is never freed while a held present counts a use.
    for (i = 0; i < service->Info.OutputCount; i++) {
        held = DisplayHeldList(&service->Outputs[i]);
        if (held == NULL) {
            continue;
        }
        status = __CheckHeldList(service, i, held, now);
        if (status != OS_EOK && firstError == OS_EOK) {
            firstError = status;
        }
    }
    return firstError;
}

bool
DisplayServiceRenderWaiting(
    _In_  const struct DisplayService* service,
    _Out_ struct DisplayRenderWait*    waitOut)
{
    struct DisplayList* held;
    bool                waiting = false;
    uint32_t            i;

    for (i = 0; i < service->Info.OutputCount; i++) {
        held = DisplayHeldList(&service->Outputs[i]);
        if (held == NULL) {
            continue;
        }

        // A deadline of zero is not set yet, which needs a check at once, so
        // it is the earliest of all.
        if (!waiting || held->Deadline < waitOut->Deadline) {
            waitOut->Deadline = held->Deadline;
            waitOut->Source = held->Image->Render.Source;
            waitOut->Changes = held->Changes;
            waiting = true;
        }
    }
    return waiting;
}

void
DisplayRenderSourceEnd(
    _In_ struct DisplayService*   service,
    _In_ struct DisplayImageSlot* image)
{
    if (image->Render.Source != NULL) {
        service->Backend.RenderSources->Destroy(service->Backend.Device, image->Render.Source);
    }
    image->Render = (struct DisplayRenderSource) { .State = DisplayRenderSourceNone };
}
