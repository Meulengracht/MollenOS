/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "protocol_private.h"
#include <ddk/graphics/progress_record.h>
#include <os/convert/grants.h>

/**
 * @brief Authenticate the request, check the wire token and give out the
 *        record token.
 * @param recordOut Receives the wire token of the record. Unchanged on error.
 * @param sessionGenerationOut Receives the importing session's generation.
 *                             Unchanged on error.
 * @return OS_EOK, or the first error, with nothing written to the outputs.
 */
static oserr_t
__OpenProgress(
    _In_    const struct gracht_message*         message,
    _In_    const struct ctt_graphicssessionref* sessionRef,
    _In_    const struct sys_grant_token*        wireImageToken,
    _Out_   struct sys_grant_token*              recordOut,
    _Out_   uint64_t*                            sessionGenerationOut)
{
    struct GraphicsRequest    request;
    struct GraphicsSessionRef session = __GraphicsSessionFromWire(sessionRef);
    GrantToken_t              imageToken;
    GrantToken_t              record;
    uint64_t                  sessionGeneration;
    oserr_t                   status;

    status = GraphicsRequestBegin(message, &request);
    if (status != OS_EOK) {
        return status;
    }
    // The conversion checks the token fields. The core reads only the export
    // ID and the secret, and never hands the image token to the kernel.
    status = __FromSysGrantToken(wireImageToken, &imageToken);
    if (status != OS_EOK) {
        return status;
    }
    status = GraphicsOpenProgress(
        request.Service,
        &request.Caller,
        &session,
        &imageToken,
        &record,
        &sessionGeneration
    );
    if (status != OS_EOK) {
        return status;
    }
    // The conversion checks the token fields before it writes the wire token.
    status = __ToSysGrantToken(&record, recordOut);
    if (status != OS_EOK) {
        return status;
    }
    *sessionGenerationOut = sessionGeneration;
    return OS_EOK;
}

void
ctt_graphics_open_progress_invocation(
    _In_    struct gracht_message*               message,
    _In_    const struct ctt_graphicssessionref* sessionRef,
    _In_    const struct sys_grant_token*        imageToken)
{
    struct sys_grant_token record = { 0 };
    uint64_t               sessionGeneration = 0;
    oserr_t                status;

    status = __OpenProgress(message, sessionRef, imageToken, &record, &sessionGeneration);

    // A lost reply gives nothing away. The caller gets the same token again
    // by repeating the request. An error reply carries an empty token and a
    // zero generation.
    ctt_graphics_open_progress_response(message, status, &record, sessionGeneration);
}
