/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "protocol_private.h"
#include <ddk/graphics/job.h>
#include <os/convert/grants.h>

void
ctt_graphics_get_resource_limits_invocation(
    _In_    struct gracht_message*               message,
    _In_    const struct ctt_graphicssessionref* sessionRef)
{
    struct GraphicsRequest request;
    struct GraphicsSessionRef session = __GraphicsSessionFromWire(sessionRef);
    struct GraphicsSessionInfo sessionInfo;
    struct GraphicsDeviceInfo device;
    struct ctt_graphicsresourcelimits response = { 0 };
    oserr_t status;

    status = GraphicsRequestBegin(message, &request);
    if (status == OS_EOK) {
        status = GraphicsSessionQuery(request.Service, &request.Caller, &session, &sessionInfo);
    }
    if (status == OS_EOK) {
        GraphicsServiceDescribe(request.Service, &device);
        response.MaxBuffers = device.Resources.MaxBuffers;
        response.MaxJobs = device.Resources.MaxJobs;
        response.MaxBufferBytes = device.Resources.MaxBufferBytes;
        response.MaxSessionBytes = device.Resources.MaxSessionBytes;
    }
    ctt_graphics_get_resource_limits_response(message, status, &response);
}

void
ctt_graphics_get_job_limits_invocation(
    _In_    struct gracht_message*               message,
    _In_    const struct ctt_graphicssessionref* sessionRef)
{
    struct GraphicsRequest request;
    struct GraphicsSessionRef session = __GraphicsSessionFromWire(sessionRef);
    struct GraphicsSessionInfo sessionInfo;
    struct GraphicsDeviceInfo device;
    struct ctt_graphicsjoblimits response = { 0 };
    oserr_t status;

    status = GraphicsRequestBegin(message, &request);
    if (status == OS_EOK) {
        status = GraphicsSessionQuery(request.Service, &request.Caller, &session, &sessionInfo);
    }
    if (status == OS_EOK) {
        GraphicsServiceDescribe(request.Service, &device);
        response.MaxAccesses = device.Resources.MaxJobAccesses;
        response.MaxDependencies = device.Resources.MaxJobDependencies;
    }
    ctt_graphics_get_job_limits_response(message, status, &response);
}

void
ctt_graphics_create_buffer_invocation(
    _In_    struct gracht_message*               message,
    _In_    const struct ctt_graphicssessionref* sessionRef,
    _In_    uint64_t                             creationId,
    _In_    uint64_t                             size)
{
    struct GraphicsRequest request;
    struct GraphicsSessionRef session = __GraphicsSessionFromWire(sessionRef);
    struct GraphicsObjectRef buffer;
    struct ctt_graphicsobjectref response = { 0 };
    oserr_t status;

    status = GraphicsRequestBegin(message, &request);
    if (status == OS_EOK) {
        status = GraphicsBufferCreate(request.Service, &request.Caller, &session, creationId, size, &buffer);
    }
    if (status == OS_EOK) {
        response.Slot = buffer.Slot;
        response.Generation = buffer.Generation;
        response.Type = buffer.Type;
    }
    ctt_graphics_create_buffer_response(message, status, &response);
}

/**
 * @brief Authenticate the request, check the wire token and import it.
 * @param bufferOut Receives the wire reference. Unchanged on error.
 * @param sizeOut Receives the buffer size. Unchanged on error.
 * @return OS_EOK, or the first error, with nothing written to the outputs.
 */
static oserr_t
__ImportBuffer(
    _In_    const struct gracht_message*         message,
    _In_    const struct ctt_graphicssessionref* sessionRef,
    _In_    uint64_t                             creationId,
    _In_    const struct sys_grant_token*        wireToken,
    _Out_   struct ctt_graphicsobjectref*        bufferOut,
    _Out_   uint64_t*                            sizeOut)
{
    struct GraphicsRequest    request;
    struct GraphicsSessionRef session = __GraphicsSessionFromWire(sessionRef);
    struct GraphicsObjectRef  buffer;
    GrantToken_t              token;
    uint64_t                  size;
    oserr_t                   status;

    status = GraphicsRequestBegin(message, &request);
    if (status != OS_EOK) {
        return status;
    }
    // The conversion checks the token fields. The kernel checks the secret
    // and the receiver when the storage attaches the token.
    status = __FromSysGrantToken(wireToken, &token);
    if (status != OS_EOK) {
        return status;
    }
    status = GraphicsBufferImport(request.Service, &request.Caller, &session, creationId, &token, &buffer, &size);
    if (status != OS_EOK) {
        return status;
    }
    *bufferOut = __GraphicsObjectToWire(&buffer);
    *sizeOut = size;
    return OS_EOK;
}

void
ctt_graphics_import_buffer_invocation(
    _In_    struct gracht_message*               message,
    _In_    const struct ctt_graphicssessionref* sessionRef,
    _In_    const uint64_t                       creationId,
    _In_    const struct sys_grant_token*        token)
{
    struct ctt_graphicsobjectref response = { 0 };
    uint64_t                     size = 0;
    oserr_t                      status;

    status = __ImportBuffer(message, sessionRef, creationId, token, &response, &size);

    // A lost reply does not undo the import. The client gets the same buffer
    // again by repeating the request with the same creation ID and token. An
    // error reply carries a zero reference and a zero size.
    ctt_graphics_import_buffer_response(message, status, &response, size);
}

void
ctt_graphics_query_buffer_invocation(
    _In_    struct gracht_message*               message,
    _In_    const struct ctt_graphicssessionref* sessionRef,
    _In_    const struct ctt_graphicsobjectref*  bufferRef)
{
    struct GraphicsRequest request;
    struct GraphicsSessionRef session = __GraphicsSessionFromWire(sessionRef);
    struct GraphicsObjectRef buffer = __GraphicsObjectFromWire(bufferRef);
    struct GraphicsBufferInfo info;
    struct ctt_graphicsbufferinfo response = { 0 };
    oserr_t status;

    status = GraphicsRequestBegin(message, &request);
    if (status == OS_EOK) {
        status = GraphicsBufferQuery(request.Service, &request.Caller, &session, &buffer, &info);
    }
    if (status == OS_EOK) {
        response.Size = info.Size;
        response.PendingUses = info.PendingUses;
    }
    ctt_graphics_query_buffer_response(message, status, &response);
}

void
ctt_graphics_release_buffer_invocation(
    _In_    struct gracht_message*               message,
    _In_    const struct ctt_graphicssessionref* sessionRef,
    _In_    const struct ctt_graphicsobjectref*  bufferRef)
{
    struct GraphicsRequest request;
    struct GraphicsSessionRef session = __GraphicsSessionFromWire(sessionRef);
    struct GraphicsObjectRef buffer = __GraphicsObjectFromWire(bufferRef);
    oserr_t status;

    status = GraphicsRequestBegin(message, &request);
    if (status == OS_EOK) {
        status = GraphicsBufferRelease(request.Service, &request.Caller, &session, &buffer);
    }
    ctt_graphics_release_buffer_response(message, status);

    // Pending waits on the released buffer end with OS_ENOENT. Send those replies now.
    GraphicsWaitRepliesAnswer();
}

void
ctt_graphics_poll_completion_invocation(
    _In_    struct gracht_message*               message,
    _In_    const struct ctt_graphicssessionref* sessionRef,
    _In_    const struct ctt_graphicsobjectref*  completionRef)
{
    struct GraphicsRequest request;
    struct GraphicsSessionRef session = __GraphicsSessionFromWire(sessionRef);
    struct GraphicsObjectRef completion = __GraphicsObjectFromWire(completionRef);
    oserr_t result = OS_EOK;
    oserr_t status;

    status = GraphicsRequestBegin(message, &request);
    if (status == OS_EOK) {
        status = GraphicsCompletionPoll(request.Service, &request.Caller, &session, &completion, &result);
    }
    ctt_graphics_poll_completion_response(message, status, result);
}

void
ctt_graphics_release_completion_invocation(
    _In_    struct gracht_message*               message,
    _In_    const struct ctt_graphicssessionref* sessionRef,
    _In_    const struct ctt_graphicsobjectref*  completionRef)
{
    struct GraphicsRequest request;
    struct GraphicsSessionRef session = __GraphicsSessionFromWire(sessionRef);
    struct GraphicsObjectRef completion = __GraphicsObjectFromWire(completionRef);
    oserr_t status;

    status = GraphicsRequestBegin(message, &request);
    if (status == OS_EOK) {
        status = GraphicsCompletionRelease(request.Service, &request.Caller, &session, &completion);
    }
    ctt_graphics_release_completion_response(message, status);

    // Pending waits on the released completion end with OS_ENOENT. Send those
    // replies now.
    GraphicsWaitRepliesAnswer();
}
