/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 *
 * Display protocol
 * - Attaching the contract to a server, authenticating requests, sending
 *   events and handling disconnects.
 */

#include <errno.h>
#include <os/syslog.h>
#include <string.h>
#include "protocol_private.h"

/**
 * The generated handlers get no context, so a module serves one display
 * contract, and the binding is kept here.
 */
static struct __DisplayBinding {
    gracht_server_t*       Server;
    struct DisplayService* Service;
    DisplayAuthenticateFn  Authenticate;
    struct usched_mtx*     Lock;
} g_binding;

oserr_t
DisplayAuthenticateVali(
    _In_  const struct gracht_message* message,
    _Out_ struct DisplayCaller*        callerOut)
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
    callerOut->Capabilities = (Capabilities_t)security->capabilities;
    return OS_EOK;
#else
    // Host sockets have other credentials. The host tests pass their own
    // function, so this one never reads them as Vali identities.
    (void)message;
    (void)callerOut;
    return OS_EPERMISSIONS;
#endif
}

// Allows a session only for a caller that holds the capability. The
// capabilities come from the kernel through the authentication of the request,
// never from the message.
static oserr_t
__CheckCapability(
    _In_ const struct DisplayCaller* caller,
    _In_ Capabilities_t              capability,
    _In_ const char*                 name)
{
    if ((caller->Capabilities & capability) != capability) {
        WARNING("display: caller %llu has no %s capability, its open is refused",
                (unsigned long long)caller->Principal, name);
        return OS_EPERMISSIONS;
    }
    return OS_EOK;
}

static oserr_t
__CheckControlCapability(
    _In_ void*                       context,
    _In_ const struct DisplayCaller* caller)
{
    (void)context;
    return __CheckCapability(caller, CAPABILITY_DISPLAY_CONTROL, "display-control");
}

static oserr_t
__CheckConsoleCapability(
    _In_ void*                       context,
    _In_ const struct DisplayCaller* caller)
{
    (void)context;
    return __CheckCapability(caller, CAPABILITY_DISPLAY_CONSOLE, "display-console");
}

static const struct DisplayControlCheck g_capabilityControl = {
    .Check        = __CheckControlCapability,
    .CheckConsole = __CheckConsoleCapability,
    .Context      = NULL
};

const struct DisplayControlCheck*
DisplayCapabilityControlCheck(void)
{
    return &g_capabilityControl;
}

static void
__SendPresented(
    _In_ uint64_t                       endpoint,
    _In_ uint32_t                       output,
    _In_ const struct DisplayObjectRef* image,
    _In_ uint64_t                       sequence,
    _In_ uint64_t                       time)
{
    struct ctt_displayobjectref wire = __DisplayObjectToWire(image);
    int                         result;

    if (g_binding.Server == NULL) {
        WARNING("display: presented of list %llu dropped, no server is attached",
                (unsigned long long)sequence);
        return;
    }
    result = ctt_display_event_presented_single(
        g_binding.Server,
        (gracht_conn_t)endpoint,
        output,
        &wire,
        sequence,
        time
    );
    if (result != 0) {
        ERROR("display: sending presented of list %llu failed: %i", (unsigned long long)sequence, result);
    }
}

static void
__SendReleased(
    _In_ uint64_t                       endpoint,
    _In_ const struct DisplayObjectRef* image)
{
    struct ctt_displayobjectref wire = __DisplayObjectToWire(image);
    int                         result;

    if (g_binding.Server == NULL) {
        WARNING("display: released of image %u dropped, no server is attached", image->Slot);
        return;
    }
    result = ctt_display_event_released_single(g_binding.Server, (gracht_conn_t)endpoint, &wire);
    if (result != 0) {
        ERROR("display: sending released of image %u failed: %i", image->Slot, result);
    }
}

static void
__SendOutputChanged(
    _In_ uint64_t                endpoint,
    _In_ uint32_t                output,
    _In_ enum DisplayOutputState state)
{
    int result;

    if (g_binding.Server == NULL) {
        WARNING("display: output_changed of output %u dropped, no server is attached", output);
        return;
    }
    result = ctt_display_event_output_changed_single(
        g_binding.Server,
        (gracht_conn_t)endpoint,
        output,
        (enum ctt_displayoutputstate)state
    );
    if (result != 0) {
        ERROR("display: sending output_changed of output %u failed: %i", output, result);
    }
}

static void
__SendRenderSourceReady(
    _In_ uint64_t                       endpoint,
    _In_ const struct DisplayObjectRef* image,
    _In_ oserr_t                        status)
{
    struct ctt_displayobjectref wire = __DisplayObjectToWire(image);
    int                         result;

    if (g_binding.Server == NULL) {
        WARNING("display: render_source_ready of image %u dropped, no server is attached", image->Slot);
        return;
    }
    result = ctt_display_event_render_source_ready_single(g_binding.Server, (gracht_conn_t)endpoint, &wire, status);
    if (result != 0) {
        ERROR("display: sending render_source_ready of image %u failed: %i", image->Slot, result);
    }
}

static const struct DisplayEventOps g_events = {
    .Presented         = __SendPresented,
    .Released          = __SendReleased,
    .OutputChanged     = __SendOutputChanged,
    .RenderSourceReady = __SendRenderSourceReady
};

const struct DisplayEventOps*
DisplayProtocolEvents(void)
{
    return &g_events;
}

oserr_t
DisplayProtocolAttach(
    _In_ gracht_server_t*       server,
    _In_ struct DisplayService* service,
    _In_ DisplayAuthenticateFn  authenticate,
    _In_ struct usched_mtx*     lock)
{
    int result;

    if (g_binding.Server != NULL) {
        return OS_EBUSY;
    }
    if (authenticate == NULL || lock == NULL) {
        return OS_EINVALPARAMS;
    }

    // An earlier detach leaves the contract registered.
    result = gracht_server_register_protocol(server, &ctt_display_server_protocol);
    if (result != 0 && errno != EEXIST) {
        ERROR("display: registering the display contract failed: %i", result);
        return OS_EUNKNOWN;
    }
    g_binding.Server = server;
    g_binding.Service = service;
    g_binding.Authenticate = authenticate;
    g_binding.Lock = lock;
    return OS_EOK;
}

oserr_t
DisplayProtocolDetach(
    _In_ gracht_server_t* server)
{
    if (g_binding.Server == NULL || g_binding.Server != server) {
        return OS_ENOENT;
    }

    // The contract stays registered. Gracht logs an error for a message of a contract that
    // it does not know, and sends the client one that the client logs too. syslogd draws
    // lines while the system shuts down, so its update_rows arrives after this.
    memset(&g_binding, 0, sizeof(g_binding));
    return OS_EOK;
}

void
DisplayProtocolDisconnected(
    _In_ gracht_conn_t client)
{
    struct usched_mtx* lock = g_binding.Lock;
    oserr_t            status = OS_EOK;

    if (lock == NULL) {
        return;
    }

    // A session that could not turn its outputs off stays closing. The
    // module retries it through DisplayServiceCollect. A detach while this
    // waited for the lock leaves no service.
    usched_mtx_lock(lock);
    if (g_binding.Service != NULL) {
        status = DisplayServiceDisconnect(g_binding.Service, (uint64_t)client);
    }
    usched_mtx_unlock(lock);
    if (status != OS_EOK) {
        ERROR("display: ending the sessions of connection %llu failed: %u",
              (unsigned long long)client, status);
    }
}

/**
 * @brief The checks of DisplayRequestBegin, with the module lock held.
 */
static oserr_t
__CheckRequest(
    _In_  const struct gracht_message* message,
    _Out_ struct DisplayRequest*       requestOut)
{
    struct DisplayCaller caller = { 0 };
    oserr_t              status;

    if (g_binding.Server == NULL) {
        return OS_ENOENT;
    }
    if (g_binding.Server != message->server) {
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

oserr_t
DisplayRequestBegin(
    _In_  const struct gracht_message* message,
    _Out_ struct DisplayRequest*       requestOut)
{
    struct usched_mtx* lock = g_binding.Lock;
    oserr_t            status;

    if (lock == NULL) {
        return OS_ENOENT;
    }

    // The checks come after the wait for the lock. A detach that ran meanwhile
    // has cleared the binding, and its service may be gone.
    usched_mtx_lock(lock);
    status = __CheckRequest(message, requestOut);
    if (status != OS_EOK) {
        usched_mtx_unlock(lock);
        return status;
    }
    requestOut->Lock = lock;
    return OS_EOK;
}

void
DisplayRequestEnd(
    _In_ const struct DisplayRequest* request)
{
    usched_mtx_unlock(request->Lock);
}
