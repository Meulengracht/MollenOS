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
 * Display requests
 * - The Gracht handlers of the display contract. Each one takes the module
 *   lock and authenticates the request (DisplayRequestBegin), copies the wire
 *   values, calls display-common, releases the lock and answers. An error
 *   answer carries zero outputs.
 * - A failed answer is logged. It undoes nothing: a repeated request finds
 *   the result again, as display.gr describes for each call.
 * - update_rows has no answer, so a refusal is only in the log.
 */

#include <os/convert/grants.h>
#include <os/syslog.h>
#include "protocol_private.h"

static void
__CheckAnswer(
    _In_ const char* call,
    _In_ int         result)
{
    if (result != 0) {
        ERROR("display: answering %s failed: %i", call, result);
    }
}

void
ctt_display_get_device_invocation(
    _In_ struct gracht_message* message,
    _In_ const uint32_t         index)
{
    struct DisplayRequest        request;
    struct DisplayDeviceInfo     info;
    struct ctt_displaydeviceinfo response = { 0 };
    oserr_t                      status;

    status = DisplayRequestBegin(message, &request);
    if (status == OS_EOK) {
        DisplayServiceDescribe(request.Service, &info);
        DisplayRequestEnd(&request);
    }
    if (status == OS_EOK && index != 0) {
        status = OS_ENOENT;
    }
    if (status == OS_EOK) {
        response.DeviceId = info.DeviceId;
        response.DeviceGeneration = info.DeviceGeneration;
        // The highest version open accepts. Bit 0 of Features tells whether
        // the calls of version 2 can wait on rendering on this device.
        response.CommonVersion = DISPLAY_COMMON_VERSION;
        response.Backend = (enum ctt_displaybackend)info.Backend;
        response.Features = info.Features;
        response.MaxSessions = info.MaxSessions;
        response.OutputCount = info.OutputCount;
        response.MaxImagesPerSession = info.MaxImagesPerSession;
        response.MaxImageBytes = info.MaxImageBytes;
        response.Formats = info.Formats;
        response.StrideAlignment = info.StrideAlignment;
    }
    __CheckAnswer("get_device", ctt_display_get_device_response(message, status, &response));
}

/**
 * @brief Opens the session of a request that has begun, and copies the reference
 * and the token of the session handle to the wire.
 * @return OS_EOK, or the first error with nothing written to the outputs.
 */
static oserr_t
__OpenSession(
    _In_  const struct DisplayRequest*  request,
    _In_  uuid_t                        deviceId,
    _In_  uint32_t                      version,
    _In_  uint32_t                      flags,
    _Out_ struct ctt_displaysessionref* sessionOut,
    _Out_ struct sys_grant_token*       tokenOut)
{
    struct DisplaySessionRef session;
    struct sys_grant_token   wireToken;
    GrantToken_t             token;
    oserr_t                  status;
    oserr_t                  closeStatus;

    status = DisplaySessionOpen(request->Service, &request->Caller, deviceId, version, flags, &session, &token);
    if (status != OS_EOK) {
        return status;
    }

    // A session whose token cannot reach the client would never end with its
    // client, so it is closed again. A repeated open makes a new session.
    status = __ToSysGrantToken(&token, &wireToken);
    if (status != OS_EOK) {
        ERROR("display: the session token of session %u could not be encoded: %u", session.Slot, status);
        closeStatus = DisplaySessionClose(request->Service, &request->Caller, &session);
        if (closeStatus != OS_EOK) {
            ERROR("display: closing session %u after the failed encoding failed: %u", session.Slot, closeStatus);
        }
        return status;
    }
    *sessionOut = __DisplaySessionToWire(&session);
    *tokenOut = wireToken;
    return OS_EOK;
}

void
ctt_display_open_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint32_t         version,
    _In_ const uint32_t         flags)
{
    struct DisplayRequest        request;
    struct ctt_displaysessionref session = { 0 };
    struct sys_grant_token       token = { 0 };
    oserr_t                      status;

    status = DisplayRequestBegin(message, &request);
    if (status == OS_EOK) {
        status = __OpenSession(&request, deviceId, version, flags, &session, &token);
        DisplayRequestEnd(&request);
    }
    __CheckAnswer("open", ctt_display_open_response(message, status, &session, &token));
}

void
ctt_display_close_invocation(
    _In_ struct gracht_message*              message,
    _In_ const struct ctt_displaysessionref* sessionRef)
{
    struct DisplayRequest    request;
    struct DisplaySessionRef session = __DisplaySessionFromWire(sessionRef);
    oserr_t                  status;

    status = DisplayRequestBegin(message, &request);
    if (status == OS_EOK) {
        status = DisplaySessionClose(request.Service, &request.Caller, &session);
        DisplayRequestEnd(&request);
    }
    __CheckAnswer("close", ctt_display_close_response(message, status));
}

void
ctt_display_get_output_invocation(
    _In_ struct gracht_message*              message,
    _In_ const struct ctt_displaysessionref* sessionRef,
    _In_ const uint32_t                      index)
{
    struct DisplayRequest        request;
    struct DisplaySessionRef     session = __DisplaySessionFromWire(sessionRef);
    struct DisplayOutputInfo     info;
    struct ctt_displayoutputinfo response = { 0 };
    oserr_t                      status;

    status = DisplayRequestBegin(message, &request);
    if (status == OS_EOK) {
        status = DisplayOutputQuery(request.Service, &request.Caller, &session, index, &info);
        DisplayRequestEnd(&request);
    }
    if (status == OS_EOK) {
        response.State = (enum ctt_displayoutputstate)info.State;
        response.ModeCount = info.ModeCount;
        response.ListNumber = info.ListNumber;
    }
    __CheckAnswer("get_output", ctt_display_get_output_response(message, status, &response));
}

void
ctt_display_get_mode_invocation(
    _In_ struct gracht_message*              message,
    _In_ const struct ctt_displaysessionref* sessionRef,
    _In_ const uint32_t                      output,
    _In_ const uint32_t                      index)
{
    struct DisplayRequest    request;
    struct DisplaySessionRef session = __DisplaySessionFromWire(sessionRef);
    struct DisplayMode       mode;
    struct ctt_displaymode   response = { 0 };
    oserr_t                  status;

    status = DisplayRequestBegin(message, &request);
    if (status == OS_EOK) {
        status = DisplayModeQuery(request.Service, &request.Caller, &session, output, index, &mode);
        DisplayRequestEnd(&request);
    }
    if (status == OS_EOK) {
        response.Width = mode.Width;
        response.Height = mode.Height;
        response.RefreshRate = mode.RefreshRate;
        response.Flags = mode.Flags;
    }
    __CheckAnswer("get_mode", ctt_display_get_mode_response(message, status, &response));
}

/**
 * @brief Creates the image for a request that has begun, and copies the
 * reference and token to the wire.
 * @return OS_EOK, or the first error with nothing written to the outputs.
 */
static oserr_t
__CreateImage(
    _In_  const struct DisplayRequest*              request,
    _In_  const struct ctt_displaysessionref*       sessionRef,
    _In_  uint64_t                                  creationId,
    _In_  const struct ctt_displayimagedescription* wireDescription,
    _Out_ struct ctt_displayobjectref*              imageOut,
    _Out_ struct sys_grant_token*                   tokenOut,
    _Out_ uint64_t*                                 sizeOut)
{
    struct DisplaySessionRef       session = __DisplaySessionFromWire(sessionRef);
    struct DisplayImageDescription description = __DisplayDescriptionFromWire(wireDescription);
    struct DisplayObjectRef        image;
    struct DisplayImageStorage     storage;
    struct sys_grant_token         token;
    oserr_t                        status;

    status = DisplayImageCreate(
        request->Service,
        &request->Caller,
        &session,
        creationId,
        &description,
        &image,
        &storage
    );
    if (status != OS_EOK) {
        return status;
    }

    // The image stays when the token cannot be encoded. A repeat with the
    // same creation ID meets the same error, and release_image frees it.
    status = __ToSysGrantToken(&storage.Token, &token);
    if (status != OS_EOK) {
        ERROR("display: the token of image %u could not be encoded: %u", image.Slot, status);
        return status;
    }
    *imageOut = __DisplayObjectToWire(&image);
    *tokenOut = token;
    *sizeOut = storage.Size;
    return OS_EOK;
}

void
ctt_display_create_image_invocation(
    _In_ struct gracht_message*                    message,
    _In_ const struct ctt_displaysessionref*       sessionRef,
    _In_ const uint64_t                            creationId,
    _In_ const struct ctt_displayimagedescription* description)
{
    struct DisplayRequest       request;
    struct ctt_displayobjectref image = { 0 };
    struct sys_grant_token      token = { 0 };
    uint64_t                    size = 0;
    oserr_t                     status;

    status = DisplayRequestBegin(message, &request);
    if (status == OS_EOK) {
        status = __CreateImage(&request, sessionRef, creationId, description, &image, &token, &size);
        DisplayRequestEnd(&request);
    }
    __CheckAnswer("create_image", ctt_display_create_image_response(message, status, &image, &token, size));
}

void
ctt_display_release_image_invocation(
    _In_ struct gracht_message*              message,
    _In_ const struct ctt_displaysessionref* sessionRef,
    _In_ const struct ctt_displayobjectref*  imageRef)
{
    struct DisplayRequest    request;
    struct DisplaySessionRef session = __DisplaySessionFromWire(sessionRef);
    struct DisplayObjectRef  image = __DisplayObjectFromWire(imageRef);
    oserr_t                  status;

    status = DisplayRequestBegin(message, &request);
    if (status == OS_EOK) {
        status = DisplayImageRelease(request.Service, &request.Caller, &session, &image);
        DisplayRequestEnd(&request);
    }
    __CheckAnswer("release_image", ctt_display_release_image_response(message, status));
}

void
ctt_display_check_state_invocation(
    _In_ struct gracht_message*              message,
    _In_ const struct ctt_displaysessionref* sessionRef,
    _In_ const uint32_t                      output,
    _In_ const struct ctt_displaystate*      wireState)
{
    struct DisplayRequest    request;
    struct DisplaySessionRef session = __DisplaySessionFromWire(sessionRef);
    struct DisplayState      state = __DisplayStateFromWire(wireState);
    oserr_t                  status;

    status = DisplayRequestBegin(message, &request);
    if (status == OS_EOK) {
        status = DisplayStateCheck(request.Service, &request.Caller, &session, output, &state);
        DisplayRequestEnd(&request);
    }
    __CheckAnswer("check_state", ctt_display_check_state_response(message, status));
}

void
ctt_display_apply_state_invocation(
    _In_ struct gracht_message*              message,
    _In_ const struct ctt_displaysessionref* sessionRef,
    _In_ const uint32_t                      output,
    _In_ const struct ctt_displaystate*      wireState)
{
    struct DisplayRequest    request;
    struct DisplaySessionRef session = __DisplaySessionFromWire(sessionRef);
    struct DisplayState      state = __DisplayStateFromWire(wireState);
    oserr_t                  status;

    status = DisplayRequestBegin(message, &request);
    if (status == OS_EOK) {
        status = DisplayStateApply(request.Service, &request.Caller, &session, output, &state);
        DisplayRequestEnd(&request);
    }
    __CheckAnswer("apply_state", ctt_display_apply_state_response(message, status));
}

void
ctt_display_present_invocation(
    _In_ struct gracht_message*              message,
    _In_ const struct ctt_displaysessionref* sessionRef,
    _In_ const uint32_t                      output,
    _In_ const struct ctt_displayobjectref*  imageRef,
    _In_ const uint64_t                      requestId)
{
    struct DisplayRequest    request;
    struct DisplaySessionRef session = __DisplaySessionFromWire(sessionRef);
    struct DisplayObjectRef  image = __DisplayObjectFromWire(imageRef);
    oserr_t                  status;

    status = DisplayRequestBegin(message, &request);
    if (status == OS_EOK) {
        status = DisplayImagePresent(request.Service, &request.Caller, &session, output, &image, requestId);
        DisplayRequestEnd(&request);
    }
    __CheckAnswer("present", ctt_display_present_response(message, status));
}

/**
 * @brief Shares the image for a request that has begun, and copies the token to
 * the wire.
 * @return OS_EOK, or the first error with nothing written to the output.
 */
static oserr_t
__ShareImage(
    _In_  const struct DisplayRequest*        request,
    _In_  const struct ctt_displaysessionref* sessionRef,
    _In_  const struct ctt_displayobjectref*  imageRef,
    _Out_ struct sys_grant_token*             tokenOut)
{
    struct DisplaySessionRef session = __DisplaySessionFromWire(sessionRef);
    struct DisplayObjectRef  image = __DisplayObjectFromWire(imageRef);
    struct sys_grant_token   wireToken;
    GrantToken_t             token;
    oserr_t                  status;

    status = DisplayImageShare(request->Service, &request->Caller, &session, &image, &token);
    if (status != OS_EOK) {
        return status;
    }

    // The token stays when it cannot be encoded. A repeat meets the same
    // error, and release_image revokes it.
    status = __ToSysGrantToken(&token, &wireToken);
    if (status != OS_EOK) {
        ERROR("display: the shared token of image %u could not be encoded: %u", image.Slot, status);
        return status;
    }
    *tokenOut = wireToken;
    return OS_EOK;
}

void
ctt_display_share_image_invocation(
    _In_ struct gracht_message*              message,
    _In_ const struct ctt_displaysessionref* sessionRef,
    _In_ const struct ctt_displayobjectref*  imageRef)
{
    struct DisplayRequest  request;
    struct sys_grant_token token = { 0 };
    oserr_t                status;

    status = DisplayRequestBegin(message, &request);
    if (status == OS_EOK) {
        status = __ShareImage(&request, sessionRef, imageRef, &token);
        DisplayRequestEnd(&request);
    }
    __CheckAnswer("share_image", ctt_display_share_image_response(message, status, &token));
}

void
ctt_display_attach_render_source_invocation(
    _In_ struct gracht_message*              message,
    _In_ const struct ctt_displaysessionref* sessionRef,
    _In_ const struct ctt_displayobjectref*  imageRef,
    _In_ const uuid_t                        graphicsDeviceId)
{
    struct DisplayRequest    request;
    struct DisplaySessionRef session = __DisplaySessionFromWire(sessionRef);
    struct DisplayObjectRef  image = __DisplayObjectFromWire(imageRef);
    oserr_t                  status;

    status = DisplayRequestBegin(message, &request);
    if (status == OS_EOK) {
        status = DisplayRenderSourceAttach(request.Service, &request.Caller, &session, &image, graphicsDeviceId);
        DisplayRequestEnd(&request);
    }
    __CheckAnswer("attach_render_source", ctt_display_attach_render_source_response(message, status));
}

void
ctt_display_present_rendered_invocation(
    _In_ struct gracht_message*              message,
    _In_ const struct ctt_displaysessionref* sessionRef,
    _In_ const uint32_t                      output,
    _In_ const struct ctt_displayobjectref*  imageRef,
    _In_ const uint64_t                      requestId,
    _In_ const uint64_t                      renderPoint)
{
    struct DisplayRequest    request;
    struct DisplaySessionRef session = __DisplaySessionFromWire(sessionRef);
    struct DisplayObjectRef  image = __DisplayObjectFromWire(imageRef);
    oserr_t                  status;

    status = DisplayRequestBegin(message, &request);
    if (status == OS_EOK) {
        status = DisplayImagePresentRendered(
            request.Service,
            &request.Caller,
            &session,
            output,
            &image,
            requestId,
            renderPoint
        );
        DisplayRequestEnd(&request);
    }
    __CheckAnswer("present_rendered", ctt_display_present_rendered_response(message, status));
}

/**
 * @brief Logs a refused update_rows. The console session of syslogd draws every
 * new log line and then sends the next update_rows. A line for each refusal would
 * never end, so there is at most one line in the life of the module.
 */
static void
__LogRefusedRows(
    _In_ oserr_t status)
{
    // The image left the screen or its session ended while the call was on its
    // way. That is the normal end of a drawing client and worth no line.
    if (status == OS_ENOENT || status == OS_EBUSY) {
        TRACE("display: update_rows came for an image that is not on the screen: %u", status);
        return;
    }
    WARNING_ONCE(display_update_rows, "display: update_rows is refused: %u, later refusals are not logged", status);
}

void
ctt_display_update_rows_invocation(
    _In_ struct gracht_message*              message,
    _In_ const struct ctt_displaysessionref* sessionRef,
    _In_ const struct ctt_displayobjectref*  imageRef,
    _In_ const uint32_t                      firstRow,
    _In_ const uint32_t                      rowCount)
{
    struct DisplayRequest    request;
    struct DisplaySessionRef session = __DisplaySessionFromWire(sessionRef);
    struct DisplayObjectRef  image = __DisplayObjectFromWire(imageRef);
    oserr_t                  status;

    status = DisplayRequestBegin(message, &request);
    if (status == OS_EOK) {
        status = DisplayImageUpdateRows(request.Service, &request.Caller, &session, &image, firstRow, rowCount);
        DisplayRequestEnd(&request);
    }
    if (status != OS_EOK) {
        __LogRefusedRows(status);
    }
}

void
ctt_display_set_cursor_invocation(
    _In_ struct gracht_message*               message,
    _In_ const struct ctt_displaysessionref*  sessionRef,
    _In_ const uint32_t                       output,
    _In_ const struct ctt_displaycursorstate* wireCursor)
{
    struct DisplayRequest     request;
    struct DisplaySessionRef  session = __DisplaySessionFromWire(sessionRef);
    struct DisplayCursorState cursor = {
        .Kind = (enum DisplayCursorKind)wireCursor->Kind,
        .Image = __DisplayObjectFromWire(&wireCursor->Image),
        .X = wireCursor->X,
        .Y = wireCursor->Y,
        .HotX = wireCursor->HotX,
        .HotY = wireCursor->HotY
    };
    oserr_t                   status;

    status = DisplayRequestBegin(message, &request);
    if (status == OS_EOK) {
        status = DisplayCursorSet(request.Service, &request.Caller, &session, output, &cursor);
        DisplayRequestEnd(&request);
    }
    __CheckAnswer("set_cursor", ctt_display_set_cursor_response(message, status));
}

void
ctt_display_move_cursor_invocation(
    _In_ struct gracht_message*              message,
    _In_ const struct ctt_displaysessionref* sessionRef,
    _In_ const uint32_t                      output,
    _In_ const int32_t                       x,
    _In_ const int32_t                       y)
{
    struct DisplayRequest    request;
    struct DisplaySessionRef session = __DisplaySessionFromWire(sessionRef);
    oserr_t                  status;

    status = DisplayRequestBegin(message, &request);
    if (status == OS_EOK) {
        status = DisplayCursorMove(request.Service, &request.Caller, &session, output, x, y);
        DisplayRequestEnd(&request);
    }
    __CheckAnswer("move_cursor", ctt_display_move_cursor_response(message, status));
}
