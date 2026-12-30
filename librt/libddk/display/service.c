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
 * Display service
 * - Creating and destroying the service, disconnects, closed session handles
 *   and the retry of work that failed before.
 */

#include <os/syslog.h>
#include <stdlib.h>
#include "private.h"

static bool
__ValidInfo(
    _In_ const struct DisplayDeviceInfo* info)
{
    if (!info->DeviceId || !info->DeviceGeneration) {
        return false;
    }
    if (info->Backend < DisplayBackendTest || info->Backend > DisplayBackendVirtioGpu) {
        return false;
    }
    if (!info->MaxSessions || info->MaxSessions > DISPLAY_MAX_SESSIONS) {
        return false;
    }
    if (!info->OutputCount || info->OutputCount > DISPLAY_MAX_OUTPUTS) {
        return false;
    }
    if (!info->MaxImagesPerSession || info->MaxImagesPerSession > DISPLAY_MAX_IMAGES) {
        return false;
    }
    if (!info->Formats || (info->Formats & ~DISPLAY_KNOWN_FORMATS) != 0) {
        return false;
    }

    // display-common sets the feature bits from the backend, so a module
    // cannot report a feature the library does not serve.
    if (info->Features != 0) {
        return false;
    }
    return info->MaxImageBytes != 0 && info->StrideAlignment != 0;
}

static bool
__ValidBackend(
    _In_ const struct DisplayBackend* backend)
{
    const struct DisplayBackendOps*      ops = backend->Ops;
    const struct DisplayRenderSourceOps* sources = backend->RenderSources;

    if (ops == NULL) {
        return false;
    }
    if (ops->DescribeOutput == NULL || ops->DescribeMode == NULL ||
        ops->CreateImage == NULL || ops->DestroyImage == NULL ||
        ops->ShareImage == NULL || ops->UnshareImage == NULL ||
        ops->Apply == NULL || ops->Present == NULL) {
        return false;
    }

    // SetCursor and MoveCursor are optional, but must be supplied together.
    if ((ops->SetCursor == NULL) != (ops->MoveCursor == NULL)) {
        return false;
    }

    // UpdateRows is optional and has no check. The render source calls are
    // optional too, but they come as a whole.
    if (sources == NULL) {
        return true;
    }
    return sources->Attach != NULL && sources->Read != NULL && sources->Destroy != NULL &&
           sources->PresentHeld != NULL;
}

static bool
__ValidSessionHandles(
    _In_ const struct DisplaySessionHandleOps* handles)
{
    return handles != NULL && handles->Create != NULL && handles->Revoke != NULL;
}

static bool
__ValidEvents(
    _In_ const struct DisplayEventOps* events)
{
    return events->Presented != NULL && events->Released != NULL && events->OutputChanged != NULL &&
        events->RenderSourceReady != NULL;
}

static void
__FreeService(
    _In_ struct DisplayService* service)
{
    free(service->Outputs);
    free(service->ImageStorage);
    free(service->Sessions);
    free(service);
}

oserr_t
DisplayServiceCreate(
    _In_  const struct DisplayDeviceInfo*       info,
    _In_  const struct DisplayBackend*          backend,
    _In_  const struct DisplayControlCheck*     control,
    _In_  const struct DisplaySessionHandleOps* handles,
    _In_  const struct DisplayEventOps*         events,
    _Out_ struct DisplayService**               serviceOut)
{
    struct DisplayService* service;
    size_t                 imageCount;
    uint32_t               i;

    if (!__ValidInfo(info) || !__ValidBackend(backend) || control->Check == NULL ||
        control->CheckConsole == NULL || !__ValidSessionHandles(handles) || !__ValidEvents(events)) {
        ERROR("display: the service was given invalid limits or callbacks");
        return OS_EINVALPARAMS;
    }

    service = calloc(1, sizeof(*service));
    if (service == NULL) {
        ERROR("display: no memory for the service");
        return OS_EOOM;
    }

    // Every table is allocated now, so a close or disconnect never needs
    // memory. The limits keep the multiplication small.
    imageCount = (size_t)info->MaxSessions * info->MaxImagesPerSession;
    service->Sessions = calloc(info->MaxSessions, sizeof(*service->Sessions));
    service->ImageStorage = calloc(imageCount, sizeof(*service->ImageStorage));
    service->Outputs = calloc(info->OutputCount, sizeof(*service->Outputs));
    if (service->Sessions == NULL || service->ImageStorage == NULL || service->Outputs == NULL) {
        ERROR("display: no memory for the tables of %u sessions", info->MaxSessions);
        __FreeService(service);
        return OS_EOOM;
    }

    service->State = DisplayServiceRunning;
    service->Info = *info;
    if (backend->RenderSources != NULL) {
        service->Info.Features |= DISPLAY_FEATURE_RENDER_WAIT;
    }
    if (backend->Ops->UpdateRows != NULL) {
        service->Info.Features |= DISPLAY_FEATURE_UPDATE_ROWS;
    }
    if (backend->Ops->SetCursor != NULL) {
        service->Info.Features |= DISPLAY_FEATURE_CURSOR;
    }
    service->Backend = *backend;
    service->Control = *control;
    service->SessionHandles = *handles;
    service->Events = *events;
    service->NextObjectGeneration = 1;
    for (i = 0; i < info->MaxSessions; i++) {
        service->Sessions[i].Images = &service->ImageStorage[(size_t)i * info->MaxImagesPerSession];
    }
    *serviceOut = service;
    return OS_EOK;
}

void
DisplayServiceDescribe(
    _In_  const struct DisplayService* service,
    _Out_ struct DisplayDeviceInfo*    infoOut)
{
    *infoOut = service->Info;
}

oserr_t
DisplayServiceCollect(
    _In_ struct DisplayService* service)
{
    struct DisplaySessionSlot* session;
    oserr_t                    firstError = OS_EOK;
    oserr_t                    status;
    uint32_t                   i;

    for (i = 0; i < service->Info.MaxSessions; i++) {
        session = &service->Sessions[i];
        if (session->State == DisplaySessionStateClosing) {
            status = DisplayCloseSessionSlot(service, session);
            if (status != OS_EOK && firstError == OS_EOK) {
                firstError = status;
            }
        }
        if (session->State == DisplaySessionStateFree) {
            continue;
        }
        status = DisplayCollectImages(service, session);
        if (status != OS_EOK && firstError == OS_EOK) {
            firstError = status;
        }
    }

    // A console state that came while a list of its output waited is given now,
    // when the hardware took that list.
    for (i = 0; i < service->Info.OutputCount; i++) {
        status = DisplayConsoleShow(service, i);
        if (status != OS_EOK && firstError == OS_EOK) {
            firstError = status;
        }
    }
    return firstError;
}

oserr_t
DisplayServiceDisconnect(
    _In_ struct DisplayService* service,
    _In_ uint64_t               endpoint)
{
    struct DisplaySessionSlot* session;
    oserr_t                    firstError = OS_EOK;
    oserr_t                    status;
    uint32_t                   i;

    // The client is gone, so no event goes out: closing sessions get none.
    for (i = 0; i < service->Info.MaxSessions; i++) {
        session = &service->Sessions[i];
        if (session->State != DisplaySessionStateOpen && session->State != DisplaySessionStateClosing) {
            continue;
        }
        if (session->Caller.Endpoint != endpoint) {
            continue;
        }
        status = DisplayCloseSessionSlot(service, session);
        if (status != OS_EOK && firstError == OS_EOK) {
            firstError = status;
        }
    }
    return firstError;
}

oserr_t
DisplayServiceSessionHandleClosed(
    _In_ struct DisplayService* service,
    _In_ uuid_t                 resourceId)
{
    struct DisplaySessionSlot* session;
    uint32_t                   i;

    for (i = 0; i < service->Info.MaxSessions; i++) {
        session = &service->Sessions[i];
        if (session->State != DisplaySessionStateOpen && session->State != DisplaySessionStateClosing) {
            continue;
        }
        if (session->Handle.ResourceId != resourceId) {
            continue;
        }

        // The client is gone, so no event goes out, as on a disconnect. A
        // closing session tries again to turn its outputs off, as collect
        // would, and stays closing when that fails. DisplayCloseSessionSlot
        // logs that failure.
        NOTICE("display: session %u ends, its client closed the session handle", i + 1);
        return DisplayCloseSessionSlot(service, session);
    }

    // A client that closed its session before its handle is the normal case,
    // so this is no error.
    return OS_ENOENT;
}

oserr_t
DisplayServiceDestroy(
    _In_ struct DisplayService* service)
{
    oserr_t  status;
    uint32_t i;

    // No session opens from now on. Every session closes as it would on a
    // disconnect, and the service is freed only when no storage is left.
    service->State = DisplayServiceStopping;
    for (i = 0; i < service->Info.MaxSessions; i++) {
        if (service->Sessions[i].State == DisplaySessionStateOpen) {
            service->Sessions[i].State = DisplaySessionStateClosing;
        }
    }
    status = DisplayServiceCollect(service);
    if (status != OS_EOK) {
        ERROR("display: the service could not end its sessions: %u", status);
        return status;
    }
    for (i = 0; i < service->Info.MaxSessions; i++) {
        if (service->Sessions[i].State != DisplaySessionStateFree) {
            return OS_EBUSY;
        }
    }
    __FreeService(service);
    return OS_EOK;
}
