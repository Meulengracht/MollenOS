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
 * Screen Session
 * - See screen_session.h.
 */

#include <errno.h>
#include <gracht/link/vali.h>
#include <internal/_utils.h>
#include <os/convert/grants.h>
#include <os/handle.h>
#include <os/shm.h>
#include <os/syslog.h>
#include <string.h>

#include "screen_session.h"

#include <ctt_display_service_client.h>

// The contract version the calls below are written for.
#define __DISPLAY_VERSION 3U

// Flag bit 1 of open: the session is the console.
#define __DISPLAY_OPEN_CONSOLE 2U

// Bit 1 of the features of a device: it shows a copy of an image, and the console
// session names the rows it changed.
#define __DISPLAY_FEATURE_UPDATE_ROWS (1ULL << 1)

/**
 * @brief Waits for the answer of a call. A call without an answer is dropped, so
 * the client of syslogd forgets it, and the session is lost.
 *
 * @param sent What the send of the call returned.
 * @param name Name of the call, for the log.
 * @return OS_EOK when the answer can be read, otherwise OS_EPROTOCOL.
 */
static oserr_t
__AwaitAnswer(
    _InOut_ ScreenSession_t*          session,
    _In_    struct vali_link_message* message,
    _In_    int                       sent,
    _In_    const char*               name)
{
    if (sent != 0) {
        ERROR("syslogd: sending %s to the display driver failed: errno %i", name, errno);
        session->Link = SCREEN_SESSION_LOST;
        return OS_EPROTOCOL;
    }

    if (gracht_client_await_timeout(GetGrachtClient(), &message->base,
                                    GRACHT_AWAIT_ASYNC, SCREEN_SESSION_ANSWER_MS) != 0) {
        ERROR("syslogd: the display driver did not answer %s: errno %i", name, errno);
        if (gracht_client_abandon(GetGrachtClient(), &message->base) != 0) {
            WARNING("syslogd: dropping the call %s failed: errno %i", name, errno);
        }
        session->Link = SCREEN_SESSION_LOST;
        return OS_EPROTOCOL;
    }
    return OS_EOK;
}

// Gives the answer of a call whose result was read, or logs that it was not.
static oserr_t
__Answer(
    _InOut_ ScreenSession_t* session,
    _In_    int              read,
    _In_    oserr_t          answer,
    _In_    const char*      name)
{
    if (read != 0) {
        ERROR("syslogd: reading the answer of the display driver to %s failed: errno %i", name, errno);
        session->Link = SCREEN_SESSION_LOST;
        return OS_EPROTOCOL;
    }
    return answer;
}

// Asks the driver to send its events to syslogd. A driver only knows the clients
// that asked, so without this call the events of the session get lost. The call has
// no answer.
static oserr_t
__SubscribeToDriver(
    _In_ const ScreenSession_t* session)
{
    struct vali_link_message message = VALI_MSG_INIT_HANDLE(session->DriverId);

    if (ctt_display_subscribe(GetGrachtClient(), &message.base) != 0) {
        ERROR("syslogd: subscribing to the events of the display driver failed: errno %i", errno);
        return OS_EPROTOCOL;
    }
    return OS_EOK;
}

// Reads the stride alignment of the device, and whether it wants to hear of changed
// rows. get_device needs no session.
static oserr_t
__ReadDevice(
    _InOut_ ScreenSession_t* session)
{
    struct vali_link_message     message = VALI_MSG_INIT_HANDLE(session->DriverId);
    struct ctt_displaydeviceinfo info;
    oserr_t                      answer = OS_EOK;
    oserr_t                      status;
    int                          result;

    result = ctt_display_get_device(GetGrachtClient(), &message.base, 0U);
    status = __AwaitAnswer(session, &message, result, "get_device");
    if (status != OS_EOK) {
        return status;
    }

    result = ctt_display_get_device_result(GetGrachtClient(), &message.base, &answer, &info);
    status = __Answer(session, result, answer, "get_device");
    if (status != OS_EOK) {
        return status;
    }

    if (info.StrideAlignment == 0) {
        ERROR("syslogd: the display driver reports a stride alignment of 0");
        return OS_EPROTOCOL;
    }
    session->StrideAlignment = info.StrideAlignment;
    session->Rows            = SCREEN_SESSION_ROWS_NOT_NEEDED;
    if ((info.Features & __DISPLAY_FEATURE_UPDATE_ROWS) != 0) {
        session->Rows = SCREEN_SESSION_ROWS_NEEDED;
    }
    return OS_EOK;
}

static oserr_t
__CloseReference(
    _InOut_ ScreenSession_t* session)
{
    struct vali_link_message message = VALI_MSG_INIT_HANDLE(session->DriverId);
    oserr_t                  answer = OS_EOK;
    oserr_t                  status;
    int                      result;

    result = ctt_display_close(GetGrachtClient(), &message.base, &session->Reference);
    status = __AwaitAnswer(session, &message, result, "close");
    if (status != OS_EOK) {
        return status;
    }
    result = ctt_display_close_result(GetGrachtClient(), &message.base, &answer);
    return __Answer(session, result, answer, "close");
}

static oserr_t
__ImportHandle(
    _InOut_ ScreenSession_t*              session,
    _In_    const struct sys_grant_token* wireToken)
{
    GrantToken_t token;
    oserr_t      status;

    status = __FromSysGrantToken(wireToken, &token);
    if (status != OS_EOK) {
        ERROR("syslogd: converting the token of the display session failed: %u", status);
        return status;
    }

    status = OSHandleImport(&token, &session->Handle);
    if (status != OS_EOK) {
        ERROR("syslogd: importing the handle of the display session failed: %u", status);
    }
    return status;
}

/**
 * Flow:
 * 1. Subscribe before the session exists, so none of its events is lost.
 * 2. Read what the device needs for an image.
 * 3. Open the session.
 * 4. Import the session handle. The driver ends the session when syslogd ends,
 *    which it only learns through that handle.
 */
oserr_t
ScreenSessionOpen(
    _InOut_ ScreenSession_t* session)
{
    struct vali_link_message message = VALI_MSG_INIT_HANDLE(session->DriverId);
    struct sys_grant_token   token = { 0 };
    oserr_t                  answer = OS_EOK;
    oserr_t                  status;
    oserr_t                  closeStatus;
    int                      result;

    status = __SubscribeToDriver(session);
    if (status != OS_EOK) {
        return status;
    }

    status = __ReadDevice(session);
    if (status != OS_EOK) {
        return status;
    }

    result = ctt_display_open(
        GetGrachtClient(),
        &message.base,
        session->DeviceId,
        __DISPLAY_VERSION,
        __DISPLAY_OPEN_CONSOLE
    );
    status = __AwaitAnswer(session, &message, result, "open");
    if (status != OS_EOK) {
        return status;
    }

    result = ctt_display_open_result(GetGrachtClient(), &message.base, &answer, &session->Reference, &token);
    status = __Answer(session, result, answer, "open");
    if (status != OS_EOK) {
        return status;
    }

    status = __ImportHandle(session, &token);
    if (status != OS_EOK) {
        closeStatus = __CloseReference(session);
        if (closeStatus != OS_EOK) {
            ERROR("syslogd: closing the display session without a handle failed: %u", closeStatus);
        }
    }
    return status;
}

void
ScreenSessionClose(
    _InOut_ ScreenSession_t* session)
{
    oserr_t status;

    status = __CloseReference(session);
    if (status != OS_EOK) {
        WARNING("syslogd: closing the display session failed: %u", status);
    }

    status = OSHandleRelease(&session->Handle);
    if (status != OS_EOK) {
        ERROR("syslogd: closing the handle of the display session failed: %u", status);
    }
}

oserr_t
ScreenSessionGetOutput(
    _InOut_ ScreenSession_t*              session,
    _Out_ struct ctt_displayoutputinfo* infoOut)
{
    struct vali_link_message message = VALI_MSG_INIT_HANDLE(session->DriverId);
    oserr_t                  answer = OS_EOK;
    oserr_t                  status;
    int                      result;

    result = ctt_display_get_output(GetGrachtClient(), &message.base, &session->Reference, SCREEN_SESSION_OUTPUT);
    status = __AwaitAnswer(session, &message, result, "get_output");
    if (status != OS_EOK) {
        return status;
    }
    result = ctt_display_get_output_result(GetGrachtClient(), &message.base, &answer, infoOut);
    return __Answer(session, result, answer, "get_output");
}

oserr_t
ScreenSessionGetMode(
    _InOut_ ScreenSession_t*        session,
    _In_  uint32_t                index,
    _Out_ struct ctt_displaymode* modeOut)
{
    struct vali_link_message message = VALI_MSG_INIT_HANDLE(session->DriverId);
    oserr_t                  answer = OS_EOK;
    oserr_t                  status;
    int                      result;

    result = ctt_display_get_mode(
        GetGrachtClient(),
        &message.base,
        &session->Reference,
        SCREEN_SESSION_OUTPUT,
        index
    );
    status = __AwaitAnswer(session, &message, result, "get_mode");
    if (status != OS_EOK) {
        return status;
    }
    result = ctt_display_get_mode_result(GetGrachtClient(), &message.base, &answer, modeOut);
    return __Answer(session, result, answer, "get_mode");
}

// Attaches the token of an image and maps all of its memory.
static oserr_t
__MapImage(
    _In_  const struct sys_grant_token* wireToken,
    _In_  uint64_t                      size,
    _Out_ OSHandle_t*                   mappingOut)
{
    GrantToken_t token;
    oserr_t      status;
    oserr_t      releaseStatus;

    status = __FromSysGrantToken(wireToken, &token);
    if (status != OS_EOK) {
        ERROR("syslogd: converting the token of the console image failed: %u", status);
        return status;
    }

    status = SHMAttachToken(&token, mappingOut);
    if (status != OS_EOK) {
        ERROR("syslogd: attaching the console image failed: %u", status);
        return status;
    }

    status = SHMMap(mappingOut, 0, (size_t)size, SHM_ACCESS_READ | SHM_ACCESS_WRITE);
    if (status != OS_EOK) {
        ERROR("syslogd: mapping the %llu bytes of the console image failed: %u",
              (unsigned long long)size, status);
        releaseStatus = SHMRelease(mappingOut);
        if (releaseStatus != OS_EOK) {
            ERROR("syslogd: detaching the console image failed: %u", releaseStatus);
        }
    }
    return status;
}

oserr_t
ScreenSessionReleaseImage(
    _InOut_ ScreenSession_t*                   session,
    _In_ const struct ctt_displayobjectref* image)
{
    struct vali_link_message message = VALI_MSG_INIT_HANDLE(session->DriverId);
    oserr_t                  answer = OS_EOK;
    oserr_t                  status;
    int                      result;

    result = ctt_display_release_image(GetGrachtClient(), &message.base, &session->Reference, image);
    status = __AwaitAnswer(session, &message, result, "release_image");
    if (status != OS_EOK) {
        return status;
    }
    result = ctt_display_release_image_result(GetGrachtClient(), &message.base, &answer);
    return __Answer(session, result, answer, "release_image");
}

oserr_t
ScreenSessionCreateImage(
    _InOut_ ScreenSession_t*                          session,
    _In_    const struct ctt_displayimagedescription* description,
    _Out_   struct ctt_displayobjectref*              imageOut,
    _Out_   OSHandle_t*                               mappingOut)
{
    struct vali_link_message message = VALI_MSG_INIT_HANDLE(session->DriverId);
    struct sys_grant_token   token = { 0 };
    uint64_t                 needed = (uint64_t)description->Stride * description->Height;
    uint64_t                 size = 0;
    oserr_t                  answer = OS_EOK;
    oserr_t                  status;
    oserr_t                  releaseStatus;
    int                      result;

    session->LastCreationId++;
    result = ctt_display_create_image(
        GetGrachtClient(),
        &message.base,
        &session->Reference,
        session->LastCreationId,
        description
    );
    status = __AwaitAnswer(session, &message, result, "create_image");
    if (status != OS_EOK) {
        return status;
    }

    result = ctt_display_create_image_result(
        GetGrachtClient(),
        &message.base,
        &answer,
        imageOut,
        &token,
        &size
    );
    status = __Answer(session, result, answer, "create_image");
    if (status != OS_EOK) {
        return status;
    }

    // The console draws on every row, so all of them must be in the memory.
    if (size < needed) {
        ERROR("syslogd: the console image has %llu bytes and needs %llu",
              (unsigned long long)size, (unsigned long long)needed);
        status = OS_EPROTOCOL;
    } else {
        status = __MapImage(&token, size, mappingOut);
    }
    if (status == OS_EOK) {
        return OS_EOK;
    }

    // An image that cannot be drawn on must not count as one of the two that a
    // console session can have.
    releaseStatus = ScreenSessionReleaseImage(session, imageOut);
    if (releaseStatus != OS_EOK) {
        WARNING("syslogd: giving back the image without a mapping failed: %u", releaseStatus);
    }
    return status;
}

oserr_t
ScreenSessionApply(
    _InOut_ ScreenSession_t*                   session,
    _In_ uint32_t                           mode,
    _In_ uint32_t                           listNumber,
    _In_ const struct ctt_displayobjectref* image)
{
    struct vali_link_message message = VALI_MSG_INIT_HANDLE(session->DriverId);
    struct ctt_displaystate  state = {
        .Kind       = CTT_DISPLAYSTATEKIND_IMAGE,
        .Mode       = mode,
        .ListNumber = listNumber,
        .Image      = *image
    };
    oserr_t                  answer = OS_EOK;
    oserr_t                  status;
    int                      result;

    result = ctt_display_apply_state(
        GetGrachtClient(),
        &message.base,
        &session->Reference,
        SCREEN_SESSION_OUTPUT,
        &state
    );
    status = __AwaitAnswer(session, &message, result, "apply_state");
    if (status != OS_EOK) {
        return status;
    }
    result = ctt_display_apply_state_result(GetGrachtClient(), &message.base, &answer);
    return __Answer(session, result, answer, "apply_state");
}

oserr_t
ScreenSessionUpdateRows(
    _In_ uuid_t                              driverId,
    _In_ const struct ctt_displaysessionref* session,
    _In_ const struct ctt_displayobjectref*  image,
    _In_ uint32_t                            firstRow,
    _In_ uint32_t                            rowCount)
{
    struct vali_link_message message = VALI_MSG_INIT_HANDLE(driverId);

    if (ctt_display_update_rows(GetGrachtClient(), &message.base, session, image, firstRow, rowCount) != 0) {
        return OS_EPROTOCOL;
    }
    return OS_EOK;
}
