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
 * Session handles
 * - The module's own part of the session handles: the calls display-common makes for a
 *   handle, and the end of the session of a closed handle. The rest is in
 *   modules/graphics/session-handle.
 * - main.c starts the handle service before the display service. At the unload it ends
 *   the handle service first, as its cleanup job calls display-common.
 */

#include <os/syslog.h>

#include "device.h"

static oserr_t
__CreateSessionHandle(
    _In_  void*                        context,
    _In_  uint64_t                     principal,
    _Out_ struct DisplaySessionHandle* handleOut)
{
    struct FbDisplayDevice* device = context;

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
FbDisplaySessionHandleCalls(
    _In_ struct FbDisplayDevice* device)
{
    struct DisplaySessionHandleOps calls = {
        .Create = __CreateSessionHandle,
        .Revoke = __RevokeSessionHandle,
        .Context = device
    };
    return calls;
}

/**
 * @brief Ends the session of a closed handle in display-common. The cleanup job calls it
 * with the module lock held.
 */
static void
__EndSession(
    _In_ void*  context,
    _In_ uuid_t resourceId)
{
    struct FbDisplayDevice* device = context;
    oserr_t                 status;

    // The start of the display service can fail after the job has started.
    if (device->Display == NULL) {
        return;
    }

    // OS_ENOENT: the client closed its session before its handle, which is the normal
    // case. OS_EBUSY: a list of the client waits for its time. The session stays closing,
    // and DisplayServiceCollect in the step that shows the list ends it.
    status = DisplayServiceSessionHandleClosed(device->Display, resourceId);
    if (status != OS_EOK && status != OS_ENOENT && status != OS_EBUSY) {
        ERROR("fb-display: ending the session of closed handle %u failed: %u, a later step tries again",
              resourceId, status);
    }
}

oserr_t
FbDisplaySessionHandlesStart(
    _In_  struct FbDisplayDevice* device,
    _Out_ uuid_t*                 jobOut)
{
    struct SessionHandleConfig config = {
        .Name = "fb-display",
        .Lock = device->ModuleLock,
        .EndSession = __EndSession,
        .Context = device
    };

    return SessionHandleServiceStart(&device->SessionHandles, &config, jobOut);
}
