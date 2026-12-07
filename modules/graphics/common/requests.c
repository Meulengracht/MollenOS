/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "protocol_private.h"

void
ctt_graphics_get_device_invocation(
    _In_    struct gracht_message* message,
    _In_    uint32_t               index)
{
    struct GraphicsRequest             request;
    struct GraphicsDeviceInfo          info;
    struct ctt_graphicsdeviceinfo       response = { 0 };
    oserr_t                            status;

    status = GraphicsRequestBegin(message, &request);
    if (status == OS_EOK && index != 0) {
        status = OS_ENOENT;
    }
    if (status == OS_EOK) {
        GraphicsServiceDescribe(request.Service, &info);
        response.DeviceId = info.DeviceId;
        response.DeviceGeneration = info.DeviceGeneration;
        response.CommonVersion = GRAPHICS_COMMON_VERSION;
        response.Backend = (enum ctt_graphicsbackend)info.Backend;
        response.MaxSessions = info.MaxSessions;
        response.MaxContextsPerSession = info.MaxContextsPerSession;
        response.Features = GraphicsServiceFeatures(request.Service);
        // Zero unless a V3D extension is attached. Managed storage and GPU
        // mappings alone do not make V3D or Adreno commands available.
        response.ExtensionVersion = GraphicsV3dRequestsVersion();
    }
    ctt_graphics_get_device_response(message, status, &response);
}

void
ctt_graphics_open_invocation(
    _In_    struct gracht_message* message,
    _In_    uuid_t                 deviceId,
    _In_    uint32_t               version,
    _In_    uint64_t               features)
{
    struct GraphicsRequest       request;
    struct GraphicsSessionRef    session;
    struct ctt_graphicssessionref response = { 0 };
    oserr_t                      status;

    status = GraphicsRequestBegin(message, &request);
    if (status == OS_EOK) {
        status = GraphicsSessionOpen(
            request.Service, &request.Caller, deviceId, version, features, &session
        );
    }
    if (status == OS_EOK) {
        response.DeviceGeneration = session.DeviceGeneration;
        response.Slot = session.Slot;
        response.Generation = session.Generation;
    }
    // A failed response send does not undo an open. An identical open recovers
    // the same session, which also keeps reply loss from exhausting the table.
    ctt_graphics_open_response(message, status, &response);
}

void
ctt_graphics_query_session_invocation(
    _In_    struct gracht_message*               message,
    _In_    const struct ctt_graphicssessionref* sessionRef)
{
    struct GraphicsRequest        request;
    struct GraphicsSessionRef     session = __GraphicsSessionFromWire(sessionRef);
    struct GraphicsSessionInfo    info;
    struct ctt_graphicssessioninfo response = { 0 };
    oserr_t                       status;

    status = GraphicsRequestBegin(message, &request);
    if (status == OS_EOK) {
        status = GraphicsSessionQuery(request.Service, &request.Caller, &session, &info);
    }
    if (status == OS_EOK) {
        response.Closing = info.Closing;
        response.ContextCount = info.ContextCount;
    }
    ctt_graphics_query_session_response(message, status, &response);
}

void
ctt_graphics_close_invocation(
    _In_    struct gracht_message*               message,
    _In_    const struct ctt_graphicssessionref* sessionRef)
{
    struct GraphicsRequest    request;
    struct GraphicsSessionRef session = __GraphicsSessionFromWire(sessionRef);
    oserr_t                   status;

    status = GraphicsRequestBegin(message, &request);
    if (status == OS_EOK) {
        status = GraphicsSessionClose(request.Service, &request.Caller, &session);
    }
    ctt_graphics_close_response(message, status);

    // Close ends the session's pending waits with OS_ENOENT, also when it
    // returns OS_EBUSY while jobs drain. Send those replies now.
    GraphicsWaitRepliesAnswer();
}

void
ctt_graphics_create_context_invocation(
    _In_    struct gracht_message*               message,
    _In_    const struct ctt_graphicssessionref* sessionRef,
    _In_    uint64_t                             creationId,
    _In_    uint32_t                             flags)
{
    struct GraphicsRequest       request;
    struct GraphicsSessionRef    session = __GraphicsSessionFromWire(sessionRef);
    struct GraphicsObjectRef     context;
    struct ctt_graphicsobjectref response = { 0 };
    oserr_t                      status;

    status = GraphicsRequestBegin(message, &request);
    if (status == OS_EOK) {
        status = GraphicsContextCreate(
            request.Service, &request.Caller, &session, creationId, flags, &context
        );
    }
    if (status == OS_EOK) {
        response.Slot = context.Slot;
        response.Generation = context.Generation;
        response.Type = context.Type;
    }
    ctt_graphics_create_context_response(message, status, &response);
}

void
ctt_graphics_query_context_invocation(
    _In_    struct gracht_message*               message,
    _In_    const struct ctt_graphicssessionref* sessionRef,
    _In_    const struct ctt_graphicsobjectref*  contextRef)
{
    struct GraphicsRequest        request;
    struct GraphicsSessionRef     session = __GraphicsSessionFromWire(sessionRef);
    struct GraphicsObjectRef      context = __GraphicsObjectFromWire(contextRef);
    struct GraphicsContextInfo    info;
    struct ctt_graphicscontextinfo response = { 0 };
    oserr_t                       status;

    status = GraphicsRequestBegin(message, &request);
    if (status == OS_EOK) {
        status = GraphicsContextQuery(request.Service, &request.Caller, &session, &context, &info);
    }
    if (status == OS_EOK) {
        response.Closing = info.Closing;
        response.Flags = info.Flags;
    }
    ctt_graphics_query_context_response(message, status, &response);
}

void
ctt_graphics_release_context_invocation(
    _In_    struct gracht_message*               message,
    _In_    const struct ctt_graphicssessionref* sessionRef,
    _In_    const struct ctt_graphicsobjectref*  contextRef)
{
    struct GraphicsRequest    request;
    struct GraphicsSessionRef session = __GraphicsSessionFromWire(sessionRef);
    struct GraphicsObjectRef  context = __GraphicsObjectFromWire(contextRef);
    oserr_t                   status;

    status = GraphicsRequestBegin(message, &request);
    if (status == OS_EOK) {
        status = GraphicsContextRelease(request.Service, &request.Caller, &session, &context);
    }
    ctt_graphics_release_context_response(message, status);
}
