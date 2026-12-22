/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include <os/syslog.h>
#include "private.h"

static bool
__SameCaller(
    _In_    const struct GraphicsCaller* left,
    _In_    const struct GraphicsCaller* right)
{
    return left->Principal == right->Principal && left->Endpoint == right->Endpoint;
}

static void
__SessionReference(
    _In_    const struct GraphicsService* service,
    _In_    uint32_t                      index,
    _Out_   struct GraphicsSessionRef*    reference)
{
    reference->DeviceGeneration = service->Info.DeviceGeneration;
    reference->Slot = index + 1;
    reference->Generation = service->Sessions[index].Generation;
}

oserr_t
GraphicsFindSession(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* reference,
    _Out_   struct GraphicsSessionSlot**     sessionOut)
{
    struct GraphicsSessionSlot* session;

    if (!caller->Principal) {
        return OS_EPERMISSIONS;
    }
    if (reference->DeviceGeneration != service->Info.DeviceGeneration) {
        return OS_ENOENT;
    }
    if (!reference->Slot || reference->Slot > service->Info.MaxSessions) {
        return OS_ENOENT;
    }
    session = &service->Sessions[reference->Slot - 1];
    if (session->State == GraphicsSlotFree || session->Generation != reference->Generation) {
        return OS_ENOENT;
    }

    // A valid route only tells us where replies go. The kernel-authenticated
    // principal must also match so endpoint knowledge grants no extra access.
    if (!__SameCaller(&session->Caller, caller)) {
        return OS_EPERMISSIONS;
    }
    *sessionOut = session;
    return OS_EOK;
}

oserr_t
GraphicsSessionOpen(
    _InOut_ struct GraphicsService*      service,
    _In_    const struct GraphicsCaller* caller,
    _In_    uuid_t                       deviceId,
    _In_    uint32_t                     version,
    _In_    uint64_t                     features,
    _Out_   struct GraphicsSessionRef*   sessionOut,
    _Out_   GrantToken_t*                tokenOut)
{
    struct GraphicsSessionSlot*  session;
    struct GraphicsSessionHandle handle;
    uint32_t                     freeIndex = service->Info.MaxSessions;
    uint32_t                     i;
    oserr_t                      status;

    if (!caller->Principal) {
        return OS_EPERMISSIONS;
    }
    if (deviceId != service->Info.DeviceId) {
        return OS_ENOENT;
    }
    if (version != GRAPHICS_COMMON_VERSION || (features & ~GraphicsServiceFeatures(service)) != 0) {
        return OS_ENOTSUPPORTED;
    }
    if (service->Stopping) {
        return OS_EBUSY;
    }

    for (i = 0; i < service->Info.MaxSessions; i++) {
        session = &service->Sessions[i];
        if (session->State == GraphicsSlotFree) {
            // Never wrap a generation. Exhausted slots stay unavailable rather
            // than allowing an old session reference to become valid again.
            if (session->Generation != UINT64_MAX && freeIndex == service->Info.MaxSessions) {
                freeIndex = i;
            }
            continue;
        }
        if (__SameCaller(&session->Caller, caller)) {
            if (session->State == GraphicsSlotClosing) {
                return OS_EBUSY;
            }
            // The same token again. The module closed its own reference of the
            // resource at the first open, so it cannot make a second token. A
            // client that lost the reply imports the token now. A client that
            // imported it already holds the handle, and a second import of
            // the used token fails with no harm.
            __SessionReference(service, i, sessionOut);
            *tokenOut = session->Handle.Token;
            return OS_EOK;
        }
    }
    if (freeIndex == service->Info.MaxSessions) {
        return OS_EBUSY;
    }

    // The handle comes last, so a refused open leaves no resource behind, and
    // a failed one leaves no session.
    status = service->SessionHandles.Create(service->SessionHandles.Context, caller->Principal, &handle);
    if (status != OS_EOK) {
        ERROR("graphics: making the session handle of caller %llu failed: %u",
              (unsigned long long)caller->Principal, status);
        return status;
    }

    session = &service->Sessions[freeIndex];
    session->Generation++;
    session->Caller = *caller;
    session->Handle = handle;
    session->LastCreationId = 0;
    session->Resources.LastBufferCreationId = 0;
    session->Resources.LastSubmissionId = 0;
    session->Resources.LastMappingCreationId = 0;
    session->State = GraphicsSlotActive;
    __SessionReference(service, freeIndex, sessionOut);
    *tokenOut = handle.Token;
    return OS_EOK;
}

oserr_t
GraphicsSessionQuery(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* reference,
    _Out_   struct GraphicsSessionInfo*      infoOut)
{
    struct GraphicsSessionSlot* session;
    oserr_t                    status;

    status = GraphicsFindSession(service, caller, reference, &session);
    if (status != OS_EOK) {
        return status;
    }
    infoOut->Closing = session->State == GraphicsSlotClosing;
    infoOut->ContextCount = session->ContextCount;
    return OS_EOK;
}

/**
 * @brief Revoke the token of the session's handle. Called once, when the
 * session has closed. A token the client never imported lets go of the
 * resource, and the kernel reports its ID later. That ID then names no
 * session and is ignored. A token the client imported is used up, and its
 * revoke changes nothing for the client.
 */
static void
__RevokeSessionToken(
    _In_    struct GraphicsService*           service,
    _In_    const struct GraphicsSessionSlot* session)
{
    oserr_t status;

    status = service->SessionHandles.Revoke(service->SessionHandles.Context, &session->Handle);
    if (status != OS_EOK) {
        // The kernel disables the token when the module's process ends. A
        // client that imports it before then gets a handle that names no
        // session.
        ERROR("graphics: revoking the session token of session %u failed: %u",
              (uint32_t)(session - service->Sessions) + 1, status);
    }
}

oserr_t
GraphicsCloseSessionSlot(
    _InOut_ struct GraphicsService*     service,
    _InOut_ struct GraphicsSessionSlot* session)
{
    oserr_t  firstError = OS_EOK;
    oserr_t  status;
    uint32_t i;

    session->State = GraphicsSlotClosing;
    // Drop public references first. Accepted jobs drain without a live client;
    // buffers and contexts are freed only when their internal uses have ended.
    firstError = GraphicsCloseResources(service, session);
    for (i = 0; i < service->Info.MaxContextsPerSession; i++) {
        if (session->Contexts[i].State == GraphicsSlotFree) {
            continue;
        }
        status = GraphicsReleaseContextSlot(service, session, &session->Contexts[i]);
        if (firstError == OS_EOK && status != OS_EOK) {
            firstError = status;
        }
    }
    if (firstError != OS_EOK) {
        return firstError;
    }

    __RevokeSessionToken(service, session);

    // Keep the generation in the free slot. Resetting it would make a previous
    // reference indistinguishable from the next session allocated here.
    session->State = GraphicsSlotFree;
    return OS_EOK;
}

oserr_t
GraphicsSessionClose(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* reference)
{
    struct GraphicsSessionSlot* session;
    oserr_t                    status;

    status = GraphicsFindSession(service, caller, reference, &session);
    if (status != OS_EOK) {
        return status;
    }
    return GraphicsCloseSessionSlot(service, session);
}
