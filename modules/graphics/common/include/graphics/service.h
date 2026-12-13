/**
 * Copyright, Philip Meulengracht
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
 */

#ifndef __GRAPHICS_SERVICE_H__
#define __GRAPHICS_SERVICE_H__

#include <graphics/backend.h>

struct GraphicsService;

/**
 * All calls, including disconnect and cleanup, require one serialized executor.
 * The core does not acquire a lock around backend calls. This lets a module use
 * its existing event loop without a second lock order. Outputs stay unchanged on
 * failure. No function here parses IPC or accepts an unauthenticated identity.
 */

/**
 * @brief Allocate bounded session/object storage before accepting requests.
 * @param info Nonzero identity and limits within GRAPHICS_MAX_*. DeviceGeneration
 *             must be unique for each service instance/device replacement in a
 *             boot. The module supplies a boot-stable endpoint/device generation;
 *             reusing it after restarting this core would revive old references.
 * @param backend Context/storage/job callbacks valid through successful destroy.
 *                Storage->ClientViewAccessCalls must be a value of its enum.
 * @param serviceOut Receives the created service on success.
 * @return OS_EOK, OS_EINVALPARAMS or OS_EOOM.
 */
oserr_t
GraphicsServiceCreate(
    _In_    const struct GraphicsDeviceInfo* info,
    _In_    const struct GraphicsBackend*    backend,
    _Out_   struct GraphicsService**         serviceOut);

/**
 * @brief Close all sessions and free the core after backend cleanup succeeds.
 * @param service Live core; remains valid if cleanup must be retried.
 * @return OS_EOK or the first backend cleanup error.
 */
oserr_t
GraphicsServiceDestroy(
    _InOut_ struct GraphicsService* service);

/**
 * @brief Copy the immutable device description.
 * @param service Live service.
 * @param infoOut Receives the configured identity and limits.
 */
void
GraphicsServiceDescribe(
    _In_    const struct GraphicsService* service,
    _Out_   struct GraphicsDeviceInfo*    infoOut);

/**
 * @brief Return the feature bits this service supports.
 * @param service Live service.
 * @return GRAPHICS_FEATURE_BUFFERS when the backend has storage callbacks,
 *         GRAPHICS_FEATURE_MAPPINGS when it also has memory callbacks,
 *         GRAPHICS_FEATURE_CLIENT_VIEWS when its storage has client view
 *         callbacks, and with that GRAPHICS_FEATURE_CLIENT_VIEWS_ANY_TIME when
 *         the storage states GraphicsClientViewAccessCallsNotNeeded.
 */
uint64_t
GraphicsServiceFeatures(
    _In_    const struct GraphicsService* service);

/**
 * @brief Open or find the caller's active session after version negotiation.
 * @param service Live service.
 * @param caller Identity authenticated by the receiving transport.
 * @param deviceId Requested device in this service.
 * @param version Required common version.
 * @param features Required bits. Each one must be in GraphicsServiceFeatures.
 * @param sessionOut Receives a session reference on success.
 * @return OS_EOK, OS_ENOENT, OS_ENOTSUPPORTED, OS_EBUSY or OS_EPERMISSIONS.
 */
oserr_t
GraphicsSessionOpen(
    _InOut_ struct GraphicsService*      service,
    _In_    const struct GraphicsCaller* caller,
    _In_    uuid_t                       deviceId,
    _In_    uint32_t                     version,
    _In_    uint64_t                     features,
    _Out_   struct GraphicsSessionRef*   sessionOut);

/**
 * @brief Query an authenticated session, including one awaiting cleanup.
 * @param service Live service.
 * @param caller Authenticated caller.
 * @param reference Session reference from open.
 * @param infoOut Receives current lifecycle state and context count.
 * @return OS_EOK, OS_EPERMISSIONS or OS_ENOENT for an invalid/stale reference.
 */
oserr_t
GraphicsSessionQuery(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* reference,
    _Out_   struct GraphicsSessionInfo*      infoOut);

/**
 * @brief Stop new work, drop public resources and drain the session's contexts.
 * @param service Live service.
 * @param caller Authenticated caller.
 * @param reference Session reference, invalidated only on success.
 * @return OS_EOK, lookup error, OS_EBUSY while accepted jobs drain, or backend
 *         cleanup error. Retry after backend progress on the latter two.
 */
oserr_t
GraphicsSessionClose(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* reference);

/**
 * @brief Close every session routed through a disconnected endpoint.
 * @param service Live service, called by trusted transport lifecycle code.
 * @param endpoint Endpoint from the disconnect callback, never from a request.
 * @return OS_EOK or backend cleanup error. Failed cleanup remains closing.
 */
oserr_t
GraphicsServiceDisconnect(
    _InOut_ struct GraphicsService* service,
    _In_    uint64_t                endpoint);

/**
 * @brief Retry closing sessions without depending on the departed client.
 * @param service Live service, called from its executor after backend progress.
 * @return OS_EOK or the first remaining cleanup error.
 */
oserr_t
GraphicsServiceCollect(
    _InOut_ struct GraphicsService* service);

/**
 * @brief Create a context or recover a live result using its creation ID.
 * @param service Live service.
 * @param caller Authenticated caller.
 * @param session Active session reference.
 * @param creationId Nonzero increasing ID; repeat only with identical flags.
 * @param flags Backend context flags; the foundation supports zero.
 * @param contextOut Receives the typed context reference.
 * @return OS_EOK, lookup/version/limit error or backend creation error.
 */
oserr_t
GraphicsContextCreate(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* session,
    _In_    uint64_t                         creationId,
    _In_    uint32_t                         flags,
    _Out_   struct GraphicsObjectRef*        contextOut);

/**
 * @brief Query a typed context after checking the enclosing session.
 * @param service Live service.
 * @param caller Authenticated caller.
 * @param session Session containing the context.
 * @param context Typed context reference.
 * @param infoOut Receives flags and release state.
 * @return OS_EOK or reference/authentication error.
 */
oserr_t
GraphicsContextQuery(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* session,
    _In_    const struct GraphicsObjectRef*  context,
    _Out_   struct GraphicsContextInfo*      infoOut);

/**
 * @brief Release a context after its backend confirms cleanup.
 * @param service Live service.
 * @param caller Authenticated caller.
 * @param session Session containing the context.
 * @param context Reference to invalidate after successful cleanup.
 * @return OS_EOK, reference/authentication error or retryable backend error.
 */
oserr_t
GraphicsContextRelease(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* session,
    _In_    const struct GraphicsObjectRef*  context);

#endif
