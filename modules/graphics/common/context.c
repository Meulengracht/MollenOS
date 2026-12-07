/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "private.h"

static void
__ContextReference(
    _In_    const struct GraphicsContextSlot* context,
    _In_    uint32_t                          index,
    _Out_   struct GraphicsObjectRef*         reference)
{
    reference->Slot = index + 1;
    reference->Generation = context->Generation;
    reference->Type = context->Type;
}

oserr_t
GraphicsFindContext(
    _In_    struct GraphicsService*         service,
    _In_    struct GraphicsSessionSlot*     session,
    _In_    const struct GraphicsObjectRef* reference,
    _Out_   struct GraphicsContextSlot**    contextOut)
{
    struct GraphicsContextSlot* context;

    if (!reference->Slot || reference->Slot > service->Info.MaxContextsPerSession) {
        return OS_ENOENT;
    }
    context = &session->Contexts[reference->Slot - 1];
    if (context->State == GraphicsSlotFree || context->Generation != reference->Generation) {
        return OS_ENOENT;
    }
    if (reference->Type != GraphicsObjectContext || reference->Type != context->Type) {
        return OS_ENOENT;
    }
    *contextOut = context;
    return OS_EOK;
}

oserr_t
GraphicsContextCreate(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* reference,
    _In_    uint64_t                         creationId,
    _In_    uint32_t                         flags,
    _Out_   struct GraphicsObjectRef*        contextOut)
{
    struct GraphicsSessionSlot* session;
    struct GraphicsContextSlot* context;
    void*                       backendContext = NULL;
    uint32_t                    freeIndex = service->Info.MaxContextsPerSession;
    uint32_t                    i;
    oserr_t                     status;

    status = GraphicsFindSession(service, caller, reference, &session);
    if (status != OS_EOK) {
        return status;
    }
    if (session->State != GraphicsSlotActive || service->Stopping) {
        return OS_EBUSY;
    }
    if (!creationId) {
        return OS_EINVALPARAMS;
    }

    // Search replay results before checking flags or quota. A changed retry is
    // a protocol error, and an identical retry must succeed even at the limit.
    for (i = 0; i < service->Info.MaxContextsPerSession; i++) {
        context = &session->Contexts[i];
        if (context->State == GraphicsSlotFree) {
            if (freeIndex == service->Info.MaxContextsPerSession) {
                freeIndex = i;
            }
            continue;
        }
        if (context->CreationId == creationId) {
            if (context->Flags != flags) {
                return OS_EPROTOCOL;
            }
            if (context->State == GraphicsSlotClosing) {
                return OS_EBUSY;
            }
            __ContextReference(context, i, contextOut);
            return OS_EOK;
        }
    }
    if (creationId <= session->LastCreationId) {
        return OS_ENOENT;
    }
    if (flags != 0) {
        return OS_ENOTSUPPORTED;
    }
    if (freeIndex == service->Info.MaxContextsPerSession) {
        return OS_EBUSY;
    }
    if (!service->NextObjectGeneration) {
        return OS_EOVERFLOW;
    }

    status = service->Backend.Contexts->Create(service->Backend.Device, flags, &backendContext);
    if (status != OS_EOK) {
        return status;
    }

    context = &session->Contexts[freeIndex];
    context->BackendContext = backendContext;
    context->CreationId = creationId;
    context->Flags = flags;
    context->Type = GraphicsObjectContext;
    context->Generation = service->NextObjectGeneration;
    context->State = GraphicsSlotActive;

    // A device-wide sequence also distinguishes equal slot numbers in separate
    // sessions. After the last value, zero permanently disables new allocation.
    service->NextObjectGeneration++;
    session->LastCreationId = creationId;
    session->ContextCount++;
    __ContextReference(context, freeIndex, contextOut);
    return OS_EOK;
}

oserr_t
GraphicsContextQuery(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* sessionRef,
    _In_    const struct GraphicsObjectRef*  contextRef,
    _Out_   struct GraphicsContextInfo*      infoOut)
{
    struct GraphicsSessionSlot* session;
    struct GraphicsContextSlot* context;
    oserr_t                     status;

    status = GraphicsFindSession(service, caller, sessionRef, &session);
    if (status != OS_EOK) {
        return status;
    }
    status = GraphicsFindContext(service, session, contextRef, &context);
    if (status != OS_EOK) {
        return status;
    }
    infoOut->Closing = context->State == GraphicsSlotClosing;
    infoOut->Flags = context->Flags;
    return OS_EOK;
}

oserr_t
GraphicsReleaseContextSlot(
    _InOut_ struct GraphicsService*     service,
    _InOut_ struct GraphicsSessionSlot* session,
    _InOut_ struct GraphicsContextSlot* context)
{
    oserr_t status;

    // Invalidate creation retries before entering the backend. A failed destroy
    // leaves this record and pointer intact, so another attempt can finish it.
    context->State = GraphicsSlotClosing;
    if (context->PendingJobs != 0) {
        // Accepted work still carries this backend pointer. Closing prevents new
        // submissions, but destruction must wait for confirmed job completion.
        return OS_EBUSY;
    }
    status = service->Backend.Contexts->Destroy(service->Backend.Device, context->BackendContext);
    if (status != OS_EOK) {
        return status;
    }
    context->BackendContext = NULL;
    context->State = GraphicsSlotFree;
    session->ContextCount--;
    return OS_EOK;
}

oserr_t
GraphicsContextRelease(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* sessionRef,
    _In_    const struct GraphicsObjectRef*  contextRef)
{
    struct GraphicsSessionSlot* session;
    struct GraphicsContextSlot* context;
    oserr_t                     status;

    status = GraphicsFindSession(service, caller, sessionRef, &session);
    if (status != OS_EOK) {
        return status;
    }
    status = GraphicsFindContext(service, session, contextRef, &context);
    if (status != OS_EOK) {
        return status;
    }
    return GraphicsReleaseContextSlot(service, session, context);
}
