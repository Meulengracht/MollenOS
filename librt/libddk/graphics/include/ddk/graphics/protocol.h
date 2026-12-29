/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_PROTOCOL_H__
#define __GRAPHICS_PROTOCOL_H__

#include <ddk/graphics/service.h>
#include <gracht/server.h>

/**
 * Trusted transport adapter. Read receive credentials, never payload identities.
 * Endpoint must match message->client, which Gracht supplies to disconnect hooks.
 * A Vali module uses GraphicsAuthenticateVali. Host tests supply their socket
 * credential adapter without changing the core's authentication requirements.
 */
typedef oserr_t (*GraphicsAuthenticateFn)(
    _In_ const struct gracht_message* message,
    _Out_ struct GraphicsCaller* callerOut);

/**
 * @brief Register the graphics contracts on a module's serialized server.
 * @param server Server with one receiving link and no concurrent workers.
 * @param service Live core, kept valid until detach and cleanup finish.
 * @param authenticate Trusted receive-credential adapter.
 * @return OS_EOK, OS_EBUSY if already attached, or registration error.
 * One binding per module process, matching Gracht's static invocation callbacks.
 */
oserr_t
GraphicsProtocolAttach(
    _In_ gracht_server_t*              server,
    _In_ struct GraphicsService*       service,
    _In_ GraphicsAuthenticateFn        authenticate);

/**
 * @brief Unregister contracts after stopping request dispatch.
 * Every pending wait is answered first with OS_ECANCELLED, and the storage for
 * kept wait requests is freed. Jobs are not touched. Detach before destroying
 * the core. New requests are refused from the start of the call, so none is
 * accepted while the replies are sent. The caller keeps its module lock over the
 * call, so nothing attaches in between.
 * @param server The server previously attached to this module.
 * @return OS_EOK or OS_ENOENT for a different/unattached server.
 */
oserr_t
GraphicsProtocolDetach(
    _In_ gracht_server_t* server);

/**
 * @brief Let the core make progress, then send the replies of waits that ended.
 * This is the progress entry point while a protocol is attached. Call it on
 * backend events and on a timer, also when no client sends anything. The core
 * checks deadlines only here, so the timer interval is how late a timeout
 * reply can be. It is never early.
 * @param server The attached server.
 * @param now Current monotonic time in nanoseconds (see graphics/wait.h).
 * @return OS_ENOENT for a different or unattached server, otherwise the result
 *         of GraphicsServiceProgress. Replies are sent also when progress
 *         reports an error.
 */
oserr_t
GraphicsProtocolProgress(
    _In_ gracht_server_t* server,
    _In_ uint64_t         now);

/**
 * @brief Mark an endpoint's sessions closing after Gracht reports disconnect.
 * @param client Endpoint from the trusted server callback.
 * Cleanup failures stay recorded; the module must call GraphicsServiceCollect
 * after backend progress. This callback itself cannot return an error to Gracht.
 * Pending waits of the endpoint end without a reply, and their kept requests
 * are freed.
 */
void
GraphicsProtocolDisconnected(
    _In_ gracht_conn_t client);

/**
 * @brief End the session of a closed session handle
 *        (GraphicsServiceSessionHandleClosed), then free the wait requests
 *        kept for it. The module calls it for each resource ID the kernel
 *        reports, on the serialized executor.
 * @param server The attached server.
 * @param resourceId An ID the kernel reported, never one from a message.
 * @return OS_ENOENT for a different or unattached server, otherwise the result
 *         of GraphicsServiceSessionHandleClosed.
 */
oserr_t
GraphicsProtocolSessionHandleClosed(
    _In_ gracht_server_t* server,
    _In_ uuid_t           resourceId);

/**
 * @brief Translate Vali kernel receive credentials into a core identity.
 * @param message Request supplied by the Vali IPC link.
 * @param callerOut Receives principal and endpoint on success.
 * @return OS_EOK or OS_EPERMISSIONS; always rejects non-Vali builds.
 */
oserr_t
GraphicsAuthenticateVali(
    _In_ const struct gracht_message* message,
    _Out_ struct GraphicsCaller* callerOut);

#endif
