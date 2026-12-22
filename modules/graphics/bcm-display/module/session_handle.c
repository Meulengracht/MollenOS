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
 * bcm-display session handles (E1 of docs/display-session-end-design.md)
 * - The module's own part of the session handles: the calls display-common
 *   makes for a handle, and the end of the session of a closed handle. The
 *   queue, the registration, the cleanup job and their order are in
 *   modules/graphics/session-handle, which the V3D module uses as well.
 * - main.c starts the handle service before the display service
 *   (BcmDisplaySessionHandlesStart). At the unload it stops the handle
 *   service, joins the cleanup job and closes the handle service, and only
 *   then stops the display service, because the job calls display-common.
 */

#include <ddk/utils.h>

#include "device.h"

static oserr_t
__CreateSessionHandle(
    _In_  void*                        context,
    _In_  uint64_t                     principal,
    _Out_ struct DisplaySessionHandle* handleOut)
{
    struct BcmDisplayDevice* device = context;

    return SessionHandleCreate(&device->SessionHandles, principal, &handleOut->ResourceId, &handleOut->Token);
}

static oserr_t
__RevokeSessionHandle(
    _In_ void*                              context,
    _In_ const struct DisplaySessionHandle* handle)
{
    (void)context;

    // display-common logs a failure with the number of the session.
    return SessionHandleRevoke(&handle->Token);
}

struct DisplaySessionHandleOps
BcmDisplaySessionHandleCalls(
    _In_ struct BcmDisplayDevice* device)
{
    struct DisplaySessionHandleOps calls = {
        .Create = __CreateSessionHandle,
        .Revoke = __RevokeSessionHandle,
        .Context = device
    };
    return calls;
}

/**
 * @brief Ends the session of a closed handle in display-common. The cleanup
 * job calls it with ModuleLock held.
 */
static void
__EndSession(
    _In_ void*  context,
    _In_ uuid_t resourceId)
{
    struct BcmDisplayDevice* device = context;
    oserr_t                  status;

    // The display service stops only after the job ended, so this only
    // guards against a start that failed.
    if (device->Display == NULL) {
        return;
    }

    // A client that closed its session before its handle leaves an ID that
    // names no session. That is the normal case and no error.
    // OS_EBUSY: the scaler has not taken the client's last list yet, so the
    // list that turns the output off must wait. The session stays closing
    // and keeps control, and DisplayServiceCollect of a later worker step
    // ends it.
    status = DisplayServiceSessionHandleClosed(device->Display, resourceId);
    if (status == OS_EBUSY) {
        NOTICE("bcm-display: the session of closed handle %u waits for the scaler to take its last list, "
               "a later worker step ends it", resourceId);
    } else if (status != OS_EOK && status != OS_ENOENT) {
        ERROR("bcm-display: ending the session of closed handle %u failed: %u, collect tries again",
              resourceId, status);
    }
}

oserr_t
BcmDisplaySessionHandlesStart(
    _In_  struct BcmDisplayDevice* device,
    _Out_ uuid_t*                  jobOut)
{
    struct SessionHandleConfig config = {
        .Name = "bcm-display",
        .Lock = device->ModuleLock,
        .EndSession = __EndSession,
        .Context = device
    };

    return SessionHandleServiceStart(&device->SessionHandles, &config, jobOut);
}
