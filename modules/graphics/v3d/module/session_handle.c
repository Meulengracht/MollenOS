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
 * V3D module: the session handles (docs/display-session-end-design.md).
 * This is the module's own part: the calls the graphics core makes for a
 * handle, and the end of the session of a closed handle. The queue, the
 * registration, the cleanup job and their order are in
 * modules/graphics/session-handle, which the bcm-display module uses as well.
 *
 * The worker starts the handle service right before the graphics service
 * (service.c), as the first open needs it. At the unload main.c stops the
 * handle service, joins the cleanup job, closes the handle service, and only
 * then stops the graphics service, because the job calls the core.
 */

#include <ddk/utils.h>

#include "device.h"

static oserr_t
__CreateSessionHandle(
    _In_  void*                         context,
    _In_  uint64_t                      principal,
    _Out_ struct GraphicsSessionHandle* handleOut)
{
    struct V3dDevice* device = context;

    return SessionHandleCreate(&device->SessionHandles, principal, &handleOut->ResourceId, &handleOut->Token);
}

static oserr_t
__RevokeSessionHandle(
    _In_ void*                               context,
    _In_ const struct GraphicsSessionHandle* handle)
{
    (void)context;

    // The core logs a failure with the number of the session.
    return SessionHandleRevoke(&handle->Token);
}

struct GraphicsSessionHandleOps
V3dSessionHandleCalls(
    _In_ struct V3dDevice* device)
{
    struct GraphicsSessionHandleOps calls = {
        .Create = __CreateSessionHandle,
        .Revoke = __RevokeSessionHandle,
        .Context = device
    };
    return calls;
}

/**
 * @brief Ends the session of a closed handle in the graphics core. The
 * cleanup job calls it with the module lock held.
 */
static void
__EndSession(
    _In_ void*  context,
    _In_ uuid_t resourceId)
{
    struct V3dDevice* device = context;
    uuid_t            deviceId = device->Platform->Base.Id;
    oserr_t           status;

    // OS_ENOENT: a client that closed its session before its handle leaves an
    // ID that names no session. That is the normal case and no error. After
    // a graphics service that failed to start, every ID gets that answer.
    // OS_EBUSY: jobs the client sent have not ended yet. The session stays
    // closing, and the progress call of a later worker step ends it.
    status = GraphicsProtocolSessionHandleClosed(device->Server, resourceId);
    if (status == OS_EBUSY) {
        NOTICE("V3D %u: the session of closed handle %u waits for its jobs to end, a later worker step ends it",
            deviceId, resourceId);
    } else if (status != OS_EOK && status != OS_ENOENT) {
        ERROR("V3D %u: ending the session of closed handle %u failed: %u, the worker tries again",
            deviceId, resourceId, status);
    }
}

oserr_t
V3dSessionHandlesStart(
    _In_ struct V3dDevice* device)
{
    struct SessionHandleConfig config = {
        .Name = "V3D",
        .Lock = device->ModuleLock,
        .EndSession = __EndSession,
        .Context = device
    };

    return SessionHandleServiceStart(&device->SessionHandles, &config, &device->CleanupJob);
}
