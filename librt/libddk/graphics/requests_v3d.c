/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "protocol_private.h"
#include <ddk/graphics/protocol_v3d.h>
#include <ctt_graphics_v3d_service_server.h>
#include <os/syslog.h>
#include <string.h>

/**
 * The V3D extension attached to the service, if any. Handlers is NULL while no
 * extension is attached. The generated invocation callbacks have no user
 * pointer, so this is kept here, like the common binding in protocol.c.
 */
static struct __V3dBinding {
    const struct GraphicsV3dHandlers* Handlers;
    void*                             Extension;
} g_v3d;

oserr_t
GraphicsProtocolAttachV3d(
    _In_ gracht_server_t*                  server,
    _In_ const struct GraphicsV3dHandlers* handlers,
    _In_ void*                             extension)
{
    struct GraphicsService*   service;
    struct GraphicsDeviceInfo info;

    service = GraphicsProtocolService(server);
    if (service == NULL) {
        return OS_ENOENT;
    }
    if (g_v3d.Handlers != NULL) {
        return OS_EBUSY;
    }
    if (handlers == NULL || handlers->Version == 0 ||
        handlers->DescribeGpu == NULL || handlers->SubmitCommandList == NULL) {
        return OS_EINVALPARAMS;
    }

    // get_device reports the backend kind of the core next to the extension
    // version. A V3D extension on a core of another kind would make that
    // description contradict itself.
    GraphicsServiceDescribe(service, &info);
    if (info.Backend != GraphicsBackendV3d) {
        ERROR("graphics: a V3D extension needs a core of the V3D backend kind, not %u",
            (uint32_t)info.Backend);
        return OS_EINVALPARAMS;
    }
    g_v3d.Handlers = handlers;
    g_v3d.Extension = extension;
    return OS_EOK;
}

oserr_t
GraphicsProtocolDetachV3d(
    _In_ gracht_server_t* server)
{
    if (GraphicsProtocolService(server) == NULL || g_v3d.Handlers == NULL) {
        return OS_ENOENT;
    }
    GraphicsV3dRequestsReset();
    return OS_EOK;
}

void
GraphicsV3dRequestsReset(void)
{
    memset(&g_v3d, 0, sizeof(g_v3d));
}

uint32_t
GraphicsV3dRequestsVersion(void)
{
    return g_v3d.Handlers != NULL ? g_v3d.Handlers->Version : 0;
}

/**
 * @brief Answer a V3D request of a service without the extension.
 * The session is checked first, as for every other request. A caller without
 * the session gets the lookup error, never OS_ENOTSUPPORTED.
 * @return The session lookup error, or OS_ENOTSUPPORTED.
 */
static oserr_t
__UnavailableExtension(
    _In_ const struct GraphicsRequest*    request,
    _In_ const struct GraphicsSessionRef* session)
{
    struct GraphicsSessionInfo info;
    oserr_t                    status;

    status = GraphicsSessionQuery(request->Service, &request->Caller, session, &info);
    if (status != OS_EOK) {
        return status;
    }
    return OS_ENOTSUPPORTED;
}

/**
 * @brief Answer describe_gpu through the extension, or as a service without it.
 * @return The status of the reply. infoOut may be partly written on error.
 */
static oserr_t
__DescribeGpu(
    _In_  const struct GraphicsRequest*    request,
    _In_  const struct GraphicsSessionRef* session,
    _In_  uint32_t                         version,
    _Out_ struct ctt_graphicsv3dinfo*      infoOut)
{
    if (g_v3d.Handlers == NULL) {
        return __UnavailableExtension(request, session);
    }
    return g_v3d.Handlers->DescribeGpu(
        g_v3d.Extension,
        request->Service,
        &request->Caller,
        session,
        version,
        infoOut
    );
}

/**
 * @brief Answer submit_cl through the extension, or as a service without it.
 * Without the extension no command is looked at and no completion is made up.
 * @return The status of the reply. completionOut is set on OS_EOK only.
 */
static oserr_t
__SubmitCommandList(
    _In_  const struct GraphicsRequest*            request,
    _In_  const struct GraphicsSessionRef*         session,
    _In_  uint32_t                                 version,
    _In_  const struct GraphicsObjectRef*          context,
    _In_  uint64_t                                 requestId,
    _In_  const struct ctt_graphicsv3dcommandlist* commands,
    _Out_ struct GraphicsObjectRef*                completionOut)
{
    if (g_v3d.Handlers == NULL) {
        return __UnavailableExtension(request, session);
    }
    return g_v3d.Handlers->SubmitCommandList(
        g_v3d.Extension,
        request->Service,
        &request->Caller,
        session,
        version,
        context,
        requestId,
        commands,
        completionOut
    );
}

void
ctt_graphics_v3d_describe_gpu_invocation(
    _In_ struct gracht_message*               message,
    _In_ const struct ctt_graphicssessionref* sessionRef,
    _In_ uint32_t                             version)
{
    struct GraphicsRequest     request;
    struct GraphicsSessionRef  session = __GraphicsSessionFromWire(sessionRef);
    struct ctt_graphicsv3dinfo response = { 0 };
    oserr_t                    status;

    // Authentication comes first, also when the extension is missing.
    status = GraphicsRequestBegin(message, &request);
    if (status == OS_EOK) {
        status = __DescribeGpu(&request, &session, version, &response);
    }

    // Every output of a failed request is zero, whatever the handler wrote.
    if (status != OS_EOK) {
        memset(&response, 0, sizeof(response));
    }
    ctt_graphics_v3d_describe_gpu_response(message, status, &response);
}

void
ctt_graphics_v3d_submit_cl_invocation(
    _In_ struct gracht_message*                   message,
    _In_ const struct ctt_graphicssessionref*     sessionRef,
    _In_ uint32_t                                 version,
    _In_ const struct ctt_graphicsobjectref*      contextRef,
    _In_ uint64_t                                 requestId,
    _In_ const struct ctt_graphicsv3dcommandlist* commands)
{
    struct GraphicsRequest       request;
    struct GraphicsSessionRef    session = __GraphicsSessionFromWire(sessionRef);
    struct GraphicsObjectRef     context = __GraphicsObjectFromWire(contextRef);
    struct GraphicsObjectRef     completion = { 0 };
    struct ctt_graphicsobjectref response = { 0 };
    oserr_t                      status;

    // Authentication comes first, also when the extension is missing.
    status = GraphicsRequestBegin(message, &request);
    if (status == OS_EOK) {
        status = __SubmitCommandList(&request, &session, version, &context, requestId, commands, &completion);
    }
    if (status == OS_EOK) {
        response = __GraphicsObjectToWire(&completion);
    }
    ctt_graphics_v3d_submit_cl_response(message, status, &response);
}
