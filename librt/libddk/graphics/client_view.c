/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "private.h"
#include <ddk/graphics/client_view.h>
#include <string.h>

static void
__ClientViewInfo(
    _In_    const struct GraphicsBufferSlot* buffer,
    _Out_   struct GraphicsClientView*       clientViewOut)
{
    clientViewOut->Token = buffer->ClientView.Token;
    clientViewOut->Size = buffer->Size;
}

/**
 * @brief Answer an export request for a buffer that already has a client view.
 * @return OS_EOK with the same token for the same access, or OS_EPROTOCOL for
 *         another access. Nothing new is created in either case.
 */
static oserr_t
__ReplayExport(
    _In_    const struct GraphicsBufferSlot* buffer,
    _In_    enum GraphicsClientViewAccess    access,
    _Out_   struct GraphicsClientView*       clientViewOut)
{
    if (buffer->ClientView.Access != access) {
        return OS_EPROTOCOL;
    }
    __ClientViewInfo(buffer, clientViewOut);
    return OS_EOK;
}

/**
 * @brief Ask the backend for a client view token and record it on the buffer.
 * @return OS_EOK, or the Export error with the buffer unchanged.
 */
static oserr_t
__ExportClientView(
    _InOut_ struct GraphicsService*       service,
    _InOut_ struct GraphicsBufferSlot*    buffer,
    _In_    enum GraphicsClientViewAccess access,
    _In_    const struct GraphicsCaller*  caller)
{
    GrantToken_t token;
    oserr_t      status;

    status = service->Backend.Storage->ClientViews->Export(
        service->Backend.Device,
        buffer->Storage,
        access,
        caller->Principal,
        &token
    );
    if (status != OS_EOK) {
        return status;
    }

    // Nothing below can fail. A failed export therefore leaves no record, and
    // the client may ask again with any access.
    buffer->ClientView.Token = token;
    buffer->ClientView.Access = access;
    buffer->ClientView.State = GraphicsClientViewExported;
    return OS_EOK;
}

oserr_t
GraphicsBufferExportClientView(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* sessionRef,
    _In_    const struct GraphicsObjectRef*  bufferRef,
    _In_    enum GraphicsClientViewAccess    access,
    _Out_   struct GraphicsClientView*       clientViewOut)
{
    struct GraphicsSessionSlot* session;
    struct GraphicsBufferSlot*  buffer;
    oserr_t                     status;

    status = GraphicsFindSession(service, caller, sessionRef, &session);
    if (status != OS_EOK) {
        return status;
    }
    if (!__GraphicsHasClientViews(service)) {
        return OS_ENOTSUPPORTED;
    }
    if (session->State != GraphicsSlotActive || service->Stopping) {
        return OS_EBUSY;
    }
    if (access != GraphicsClientViewRead && access != GraphicsClientViewReadWrite) {
        return OS_EINVALPARAMS;
    }
    status = GraphicsFindBuffer(service, session, bufferRef, &buffer);
    if (status != OS_EOK) {
        return status;
    }

    // An imported buffer belongs to the process that shared it. The client
    // maps the token it was given, so the service hands out no second one.
    if (buffer->Origin == GraphicsBufferImported) {
        return OS_ENOTSUPPORTED;
    }

    // One client view per buffer. A repeated request gets the token it was given
    // before, so a lost reply is recovered without a new kernel export.
    if (buffer->ClientView.State == GraphicsClientViewExported) {
        return __ReplayExport(buffer, access, clientViewOut);
    }
    status = __ExportClientView(service, buffer, access, caller);
    if (status != OS_EOK) {
        return status;
    }
    __ClientViewInfo(buffer, clientViewOut);
    return OS_EOK;
}

/**
 * @brief Revoke the client view token of a buffer whose public reference is gone.
 * @return OS_EOK when there was nothing to do or Revoke succeeded. Otherwise
 *         the Revoke error, with the token still recorded for a retry.
 */
static oserr_t
__RevokeClientView(
    _InOut_ struct GraphicsService*    service,
    _InOut_ struct GraphicsBufferSlot* buffer)
{
    oserr_t status;

    if (buffer->Public || buffer->ClientView.State != GraphicsClientViewExported) {
        return OS_EOK;
    }
    status = service->Backend.Storage->ClientViews->Revoke(
        service->Backend.Device,
        buffer->Storage,
        &buffer->ClientView.Token
    );
    if (status != OS_EOK) {
        return status;
    }

    // The client may keep using a mapping it made before the revoke. That is
    // the kernel's rule, and nothing here waits for the client to let go.
    // Clear the whole record. The service has no use for the token, and its
    // secret should not stay in memory.
    memset(&buffer->ClientView, 0, sizeof(buffer->ClientView));
    return OS_EOK;
}

oserr_t
GraphicsCollectClientViews(
    _InOut_ struct GraphicsService*     service,
    _InOut_ struct GraphicsSessionSlot* session)
{
    oserr_t  firstError = OS_EOK;
    oserr_t  status;
    uint32_t i;

    if (!__GraphicsHasClientViews(service)) {
        return OS_EOK;
    }
    for (i = 0; i < service->Info.Resources.MaxBuffers; i++) {
        status = __RevokeClientView(service, &session->Resources.Buffers[i]);
        if (firstError == OS_EOK && status != OS_EOK) {
            firstError = status;
        }
    }
    return firstError;
}
