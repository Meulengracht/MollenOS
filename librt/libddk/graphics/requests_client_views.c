/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "protocol_private.h"
#include <ddk/graphics/client_view.h>
#include <os/convert/grants.h>

/**
 * @brief Authenticate the request, export the client view and encode the token.
 * @param tokenOut Receives the wire token. Unchanged on error.
 * @param sizeOut Receives the buffer size. Unchanged on error.
 * @return OS_EOK, or the first error, with nothing written to the outputs.
 */
static oserr_t
__ExportClientView(
    _In_    const struct gracht_message*         message,
    _In_    const struct ctt_graphicssessionref* sessionRef,
    _In_    const struct ctt_graphicsobjectref*  bufferRef,
    _In_    enum ctt_graphicsviewaccess          access,
    _Out_   struct sys_grant_token*              tokenOut,
    _Out_   uint64_t*                            sizeOut)
{
    struct GraphicsRequest    request;
    struct GraphicsSessionRef session = __GraphicsSessionFromWire(sessionRef);
    struct GraphicsObjectRef  buffer = __GraphicsObjectFromWire(bufferRef);
    struct GraphicsClientView clientView;
    oserr_t                   status;

    status = GraphicsRequestBegin(message, &request);
    if (status != OS_EOK) {
        return status;
    }
    // The core checks the access value. An unknown value stays unknown.
    status = GraphicsBufferExportClientView(
        request.Service,
        &request.Caller,
        &session,
        &buffer,
        (enum GraphicsClientViewAccess)access,
        &clientView
    );
    if (status != OS_EOK) {
        return status;
    }
    // The conversion checks the token fields before it writes the wire token.
    status = __ToSysGrantToken(&clientView.Token, tokenOut);
    if (status != OS_EOK) {
        return status;
    }
    *sizeOut = clientView.Size;
    return OS_EOK;
}

void
ctt_graphics_export_buffer_view_invocation(
    _In_    struct gracht_message*               message,
    _In_    const struct ctt_graphicssessionref* sessionRef,
    _In_    const struct ctt_graphicsobjectref*  bufferRef,
    _In_    enum ctt_graphicsviewaccess          access)
{
    struct sys_grant_token token = { 0 };
    uint64_t               size = 0;
    oserr_t                status;

    status = __ExportClientView(message, sessionRef, bufferRef, access, &token, &size);

    // A lost reply does not undo the export. The client gets the same token
    // again by repeating the request with the same access. An error reply
    // carries an empty token and a zero size.
    ctt_graphics_export_buffer_view_response(message, status, &token, size);
}
