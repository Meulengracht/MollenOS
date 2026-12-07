/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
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
    _Out_   struct GraphicsSessionRef*   sessionOut)
{
    struct GraphicsSessionSlot* session;
    uint32_t                    freeIndex = service->Info.MaxSessions;
    uint32_t                    i;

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
            __SessionReference(service, i, sessionOut);
            return OS_EOK;
        }
    }
    if (freeIndex == service->Info.MaxSessions) {
        return OS_EBUSY;
    }

    session = &service->Sessions[freeIndex];
    session->Generation++;
    session->Caller = *caller;
    session->LastCreationId = 0;
    session->Resources.LastBufferCreationId = 0;
    session->Resources.LastSubmissionId = 0;
    session->Resources.LastMappingCreationId = 0;
    session->State = GraphicsSlotActive;
    __SessionReference(service, freeIndex, sessionOut);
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
