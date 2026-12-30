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
 * VirtIO-GPU session handles
 * - Connects ddk-session-handle to display-common so a client that exits or
 *   closes its session handle releases its scanout and cursor resources.
 */

#include <os/syslog.h>

#include "device.h"

static oserr_t
__CreateSessionHandle(
    _In_  void*                        context,
    _In_  uint64_t                     principal,
    _Out_ struct DisplaySessionHandle* handleOut)
{
    struct VirtioGpuDevice* device = context;

    return SessionHandleCreate(&device->SessionHandles, principal, &handleOut->ResourceId, &handleOut->Token);
}

static oserr_t
__RevokeSessionHandle(
    _In_ void*                              context,
    _In_ const struct DisplaySessionHandle* handle)
{
    (void)context;
    return SessionHandleRevoke(&handle->Token);
}

struct DisplaySessionHandleOps
VirtioGpuSessionHandleCalls(
    _In_ struct VirtioGpuDevice* device)
{
    struct DisplaySessionHandleOps calls = {
        .Create = __CreateSessionHandle,
        .Revoke = __RevokeSessionHandle,
        .Context = device
    };
    return calls;
}

static void
__EndSession(
    _In_ void*  context,
    _In_ uuid_t resourceId)
{
    struct VirtioGpuDevice* device = context;
    oserr_t                 status;

    if (device->Display == NULL) {
        return;
    }

    // OS_ENOENT is normal when the client closed its session before its handle.
    // OS_EBUSY means a pending list will finish closing in the next worker step.
    status = DisplayServiceSessionHandleClosed(device->Display, resourceId);
    if (status != OS_EOK && status != OS_ENOENT && status != OS_EBUSY) {
        ERROR("virtio-gpu: ending session for closed handle %u failed: %u", resourceId, status);
    }
}

oserr_t
VirtioGpuSessionHandlesStart(
    _In_  struct VirtioGpuDevice* device,
    _Out_ uuid_t*                 jobOut)
{
    struct SessionHandleConfig config = {
        .Name = "virtio-gpu",
        .Lock = device->ModuleLock,
        .EndSession = __EndSession,
        .Context = device
    };

    return SessionHandleServiceStart(&device->SessionHandles, &config, jobOut);
}
