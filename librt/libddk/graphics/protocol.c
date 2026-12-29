/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "protocol_private.h"
#include <ctt_graphics_v3d_service_server.h>
#include <ddk/graphics/job.h>
#include <ddk/graphics/wait.h>
#include <string.h>

/** Generated invocation callbacks have no user pointer; a module binds once. */
static struct __GraphicsBinding {
    gracht_server_t*         Server;
    struct GraphicsService* Service;
    GraphicsAuthenticateFn  Authenticate;
} g_binding;

oserr_t
GraphicsAuthenticateVali(
    _In_ const struct gracht_message* message,
    _Out_ struct GraphicsCaller*      callerOut)
{
#ifdef MOLLENOS
    const struct gracht_security_context* security;

    security = gracht_server_get_security_context(message);
    if (security == NULL || !security->principal) {
        return OS_EPERMISSIONS;
    }
    if (security->source != GRACHT_SECURITY_KERNEL) {
        return OS_EPERMISSIONS;
    }
    callerOut->Principal = security->principal;
    callerOut->Endpoint = (uint64_t)message->client;
    return OS_EOK;
#else
    // Host sockets have a different credential model. The test transport must
    // select its own adapter; silently interpreting those bytes as Vali IDs
    // would make the production authentication path untestable and misleading.
    (void)message;
    (void)callerOut;
    return OS_EPERMISSIONS;
#endif
}

oserr_t
GraphicsProtocolAttach(
    _In_ gracht_server_t*        server,
    _In_ struct GraphicsService* service,
    _In_ GraphicsAuthenticateFn  authenticate)
{
    oserr_t status;

    if (g_binding.Server != NULL) {
        return OS_EBUSY;
    }
    if (authenticate == NULL) {
        return OS_EINVALPARAMS;
    }
    // Places for kept wait requests come first, so no request can find them missing.
    status = GraphicsWaitRepliesCreate(service);
    if (status != OS_EOK) {
        return status;
    }
    if (gracht_server_register_protocol(server, &ctt_graphics_server_protocol)) {
        GraphicsWaitRepliesDestroy();
        return OS_EUNKNOWN;
    }
    if (gracht_server_register_protocol(server, &ctt_graphics_v3d_server_protocol)) {
        gracht_server_unregister_protocol(server, &ctt_graphics_server_protocol);
        GraphicsWaitRepliesDestroy();
        return OS_EUNKNOWN;
    }
    g_binding.Server = server;
    g_binding.Service = service;
    g_binding.Authenticate = authenticate;
    return OS_EOK;
}

oserr_t
GraphicsProtocolDetach(
    _In_ gracht_server_t* server)
{
    struct GraphicsService* service = g_binding.Service;

    if (g_binding.Server == NULL || g_binding.Server != server) {
        return OS_ENOENT;
    }

    // Requests are refused from here on. A wait that is registered after the
    // replies below would never be answered. A send does not switch jobs, but
    // with this order it does not matter if a request runs during one.
    memset(&g_binding, 0, sizeof(g_binding));
    GraphicsV3dRequestsReset();

    // No reply can be sent after detach. End every pending wait and answer it
    // with OS_ECANCELLED while the server can still send. Jobs go on.
    GraphicsServiceEndWaits(service);
    GraphicsWaitRepliesAnswer();
    gracht_server_unregister_protocol(server, &ctt_graphics_v3d_server_protocol);
    gracht_server_unregister_protocol(server, &ctt_graphics_server_protocol);
    GraphicsWaitRepliesDestroy();
    return OS_EOK;
}

oserr_t
GraphicsProtocolProgress(
    _In_ gracht_server_t* server,
    _In_ uint64_t         now)
{
    oserr_t status;

    if (g_binding.Server == NULL || g_binding.Server != server) {
        return OS_ENOENT;
    }
    status = GraphicsServiceProgress(g_binding.Service, now);

    // Reply also after a progress error. A wait that finished in this call has
    // a valid answer either way.
    GraphicsWaitRepliesAnswer();
    return status;
}

void
GraphicsProtocolDisconnected(
    _In_ gracht_conn_t client)
{
    if (g_binding.Service != NULL) {
        // The core preserves failed cleanup in Closing state. A missing client
        // does not turn a failed backend release into permission to free memory.
        (void)GraphicsServiceDisconnect(g_binding.Service, (uint64_t)client);

        // The core ended the client's waits without a reply. This frees the
        // requests kept for them.
        GraphicsWaitRepliesAnswer();
    }
}

oserr_t
GraphicsProtocolSessionHandleClosed(
    _In_ gracht_server_t* server,
    _In_ uuid_t           resourceId)
{
    oserr_t status;

    if (g_binding.Server == NULL || g_binding.Server != server) {
        return OS_ENOENT;
    }
    status = GraphicsServiceSessionHandleClosed(g_binding.Service, resourceId);

    // The core ended the client's waits without a reply. This frees the
    // requests kept for them, also while the session still closes.
    GraphicsWaitRepliesAnswer();
    return status;
}

struct GraphicsService*
GraphicsProtocolService(
    _In_ const gracht_server_t* server)
{
    if (g_binding.Server == NULL || g_binding.Server != server) {
        return NULL;
    }
    return g_binding.Service;
}

oserr_t
GraphicsRequestBegin(
    _In_ const struct gracht_message* message,
    _Out_ struct GraphicsRequest*    requestOut)
{
    struct GraphicsCaller caller = { 0 };
    oserr_t               status;

    if (g_binding.Server == NULL || g_binding.Server != message->server) {
        return OS_EPERMISSIONS;
    }
    status = g_binding.Authenticate(message, &caller);
    if (status != OS_EOK || !caller.Principal) {
        return OS_EPERMISSIONS;
    }
    if (caller.Endpoint != (uint64_t)message->client) {
        return OS_EPERMISSIONS;
    }
    requestOut->Service = g_binding.Service;
    requestOut->Caller = caller;
    return OS_EOK;
}
