/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include <os/syslog.h>
#include "private.h"
#include <stdlib.h>

static bool
__ValidLimits(
    _In_    const struct GraphicsDeviceInfo* info)
{
    if (!info->DeviceId || !info->DeviceGeneration) {
        return false;
    }
    if (!info->MaxSessions || info->MaxSessions > GRAPHICS_MAX_SESSIONS) {
        return false;
    }
    return info->MaxContextsPerSession != 0 &&
        info->MaxContextsPerSession <= GRAPHICS_MAX_CONTEXTS;
}

oserr_t
GraphicsServiceCreate(
    _In_    const struct GraphicsDeviceInfo*       info,
    _In_    const struct GraphicsBackend*          backend,
    _In_    const struct GraphicsSessionHandleOps* handles,
    _Out_   struct GraphicsService**               serviceOut)
{
    struct GraphicsService* service;
    size_t                  contextCount;
    uint32_t                i;
    oserr_t                 status;

    if (!__ValidLimits(info) || !GraphicsValidResources(info, backend)) {
        return OS_EINVALPARAMS;
    }

    if (backend->Contexts == NULL || backend->Contexts->Create == NULL ||
        backend->Contexts->Destroy == NULL) {
        return OS_EINVALPARAMS;
    }

    // Every session has a handle, or it would never end with its client.
    if (handles == NULL || handles->Create == NULL || handles->Revoke == NULL) {
        return OS_EINVALPARAMS;
    }

    if (info->Backend < GraphicsBackendTest || info->Backend > GraphicsBackendAdreno) {
        return OS_EINVALPARAMS;
    }

    // Feature bit 3 is reported from this value, so only the two known
    // values are accepted.
    if (backend->Storage != NULL &&
        backend->Storage->ClientViewAccessCalls != GraphicsClientViewAccessCallsNeeded &&
        backend->Storage->ClientViewAccessCalls != GraphicsClientViewAccessCallsNotNeeded) {
        return OS_EINVALPARAMS;
    }

    service = calloc(1, sizeof(*service));
    if (service == NULL) {
        return OS_EOOM;
    }

    // Limits above make the multiplication small on both 32-bit and 64-bit
    // targets. Allocate all table storage now so disconnect can always proceed.
    contextCount = (size_t)info->MaxSessions * info->MaxContextsPerSession;
    service->Sessions = calloc(info->MaxSessions, sizeof(*service->Sessions));
    service->ContextStorage = calloc(contextCount, sizeof(*service->ContextStorage));
    if (service->Sessions == NULL || service->ContextStorage == NULL) {
        free(service->ContextStorage);
        free(service->Sessions);
        free(service);
        return OS_EOOM;
    }

    service->Info = *info;
    service->Backend = *backend;
    service->SessionHandles = *handles;
    service->NextObjectGeneration = 1;
    for (i = 0; i < info->MaxSessions; i++) {
        service->Sessions[i].Contexts =
            &service->ContextStorage[(size_t)i * info->MaxContextsPerSession];
    }
    status = GraphicsResourcesInitialize(service);
    if (status != OS_EOK) {
        GraphicsResourcesDestroy(service);
        free(service->ContextStorage);
        free(service->Sessions);
        free(service);
        return status;
    }
    *serviceOut = service;
    return OS_EOK;
}

void
GraphicsServiceDescribe(
    _In_    const struct GraphicsService* service,
    _Out_   struct GraphicsDeviceInfo*    infoOut)
{
    *infoOut = service->Info;
}

uint64_t
GraphicsServiceFeatures(
    _In_    const struct GraphicsService* service)
{
    uint64_t features = 0;

    // Service creation only accepts memory callbacks together with storage.
    if (service->Backend.Storage != NULL) {
        features |= GRAPHICS_FEATURE_BUFFERS;
    }
    
    if (service->Backend.Memory != NULL) {
        features |= GRAPHICS_FEATURE_MAPPINGS;
    }
    
    if (__GraphicsHasClientViews(service)) {
        features |= GRAPHICS_FEATURE_CLIENT_VIEWS;

        // Bit 3 describes how clients use their views, so it comes only with
        // bit 2, and only when the storage states that the views need no
        // CPU access calls.
        if (service->Backend.Storage->ClientViewAccessCalls == GraphicsClientViewAccessCallsNotNeeded) {
            features |= GRAPHICS_FEATURE_CLIENT_VIEWS_ANY_TIME;
        }
    }

    if (service->Backend.Storage != NULL && service->Backend.Storage->Import != NULL) {
        features |= GRAPHICS_FEATURE_IMPORT;
    }

    // Progress records are made at import and shared through a client view
    // token, so bit 4 comes only with bit 5 and client views.
    if (__GraphicsHasProgressRecords(service)) {
        features |= GRAPHICS_FEATURE_PROGRESS;
    }
    return features;
}

oserr_t
GraphicsServiceCollect(
    _InOut_ struct GraphicsService* service)
{
    oserr_t firstError = OS_EOK;
    oserr_t status;
    uint32_t i;

    for (i = 0; i < service->Info.MaxSessions; i++) {
        status = GraphicsCollectResources(service, &service->Sessions[i]);
        if (firstError == OS_EOK && status != OS_EOK) {
            firstError = status;
        }
        if (service->Sessions[i].State != GraphicsSlotClosing) {
            continue;
        }
        status = GraphicsCloseSessionSlot(service, &service->Sessions[i]);
        if (firstError == OS_EOK && status != OS_EOK) {
            firstError = status;
        }
    }
    return firstError;
}

/**
 * @brief Mark a session closing whose client is gone. No more work of it is
 * accepted, and no reply can reach the client any more. Collect then frees
 * what the session holds.
 */
static void
__MarkClientGone(
    _InOut_ struct GraphicsService*     service,
    _InOut_ struct GraphicsSessionSlot* session)
{
    session->State = GraphicsSlotClosing;
    GraphicsEndWaitsWithoutReply(service, session);
}

oserr_t
GraphicsServiceDisconnect(
    _InOut_ struct GraphicsService* service,
    _In_    uint64_t                endpoint)
{
    struct GraphicsSessionSlot* session;
    uint32_t                    i;

    // Disconnect comes from the transport, not an untrusted close request. Mark
    // every matching session first; cleanup failure must not permit more work.
    for (i = 0; i < service->Info.MaxSessions; i++) {
        session = &service->Sessions[i];
        if (session->State != GraphicsSlotFree && session->Caller.Endpoint == endpoint) {
            __MarkClientGone(service, session);
        }
    }
    return GraphicsServiceCollect(service);
}

oserr_t
GraphicsServiceSessionHandleClosed(
    _InOut_ struct GraphicsService* service,
    _In_    uuid_t                  resourceId)
{
    struct GraphicsSessionSlot* session;
    uint32_t                    i;
    oserr_t                     status;

    for (i = 0; i < service->Info.MaxSessions; i++) {
        session = &service->Sessions[i];
        if (session->State == GraphicsSlotFree || session->Handle.ResourceId != resourceId) {
            continue;
        }

        NOTICE("graphics: session %u ends, its client closed the session handle", i + 1);
        __MarkClientGone(service, session);
        status = GraphicsServiceCollect(service);

        // Collect returns the first error of any session. The caller asked
        // about this one.
        return session->State == GraphicsSlotFree ? OS_EOK : status;
    }

    // A client that closed its session before its handle is the normal case,
    // so this is no error.
    return OS_ENOENT;
}

oserr_t
GraphicsServiceDestroy(
    _InOut_ struct GraphicsService* service)
{
    oserr_t  status;
    uint32_t i;

    // A failed shutdown leaves the tables intact but prevents reopening. The
    // module must keep the backend alive and retry after it makes progress.
    // Waits never keep the service alive. Pending waits end with OS_ECANCELLED,
    // and from now on a new wait gets that answer at once. The jobs they waited
    // for go on until they have drained.
    service->Stopping = true;
    GraphicsServiceEndWaits(service);

    // Readers of a progress record learn that jobs may never end now. A
    // retried destroy marks nothing new, as Stopped is already set.
    GraphicsProgressRecordsStop(service);
    for (i = 0; i < service->Info.MaxSessions; i++) {
        if (service->Sessions[i].State != GraphicsSlotFree) {
            service->Sessions[i].State = GraphicsSlotClosing;
        }
    }
    status = GraphicsServiceCollect(service);
    if (status != OS_EOK) {
        return status;
    }
    GraphicsResourcesDestroy(service);
    free(service->ContextStorage);
    free(service->Sessions);
    free(service);
    return OS_EOK;
}
