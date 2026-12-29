/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_PRIVATE_H__
#define __GRAPHICS_PRIVATE_H__

#include <ddk/graphics/service.h>
#include "resource_private.h"

enum GraphicsSlotState {
    GraphicsSlotFree,
    GraphicsSlotActive,
    // Public references still resolve while backend cleanup needs another attempt.
    GraphicsSlotClosing
};

/** One table entry, kept separate from the backend's private context state. */
struct GraphicsContextSlot {
    enum GraphicsSlotState State;
    uint64_t               Generation;
    uint64_t               CreationId;
    uint32_t               Type;
    uint32_t               Flags;
    void*                  BackendContext;
    uint32_t               PendingJobs;
};

/**
 * Session storage is preallocated. Closing never needs another allocation.
 * Handle: The session handle the module made at open. A repeated open answers
 *         with its token, and a closed handle names the session by its
 *         resource ID. Its token is revoked when the session has closed. A
 *         free slot has no handle, so State tells whether Handle is valid.
 */
struct GraphicsSessionSlot {
    enum GraphicsSlotState          State;
    uint64_t                        Generation;
    struct GraphicsCaller           Caller;
    struct GraphicsSessionHandle    Handle;
    uint64_t                        LastCreationId;
    uint32_t                        ContextCount;
    struct GraphicsContextSlot*     Contexts;
    struct GraphicsSessionResources Resources;
};

/**
 * One logical device served by a module. Limits bound every table scan.
 * LastProgressTime: The largest monotonic time in nanoseconds that a progress
 *                   call has passed in. Deadlines are checked against it, so
 *                   a deadline never counts as passed before it really has.
 */
struct GraphicsService {
    struct GraphicsDeviceInfo       Info;
    struct GraphicsBackend          Backend;
    struct GraphicsSessionHandleOps SessionHandles;
    struct GraphicsSessionSlot*     Sessions;
    struct GraphicsContextSlot*     ContextStorage;
    uint64_t                        NextObjectGeneration;
    bool                            Stopping;
    uint64_t                        LastProgressTime;
    struct GraphicsResourceStorage  Resources;
};

/**
 * @brief Resolve a session after checking caller, bounds and generations.
 * @param service Live core on its serialized executor.
 * @param caller Identity supplied by the transport.
 * @param reference Untrusted session coordinates.
 * @param sessionOut Receives internal state on success; unchanged on failure.
 * @return OS_EOK or authentication/reference error.
 */
oserr_t
GraphicsFindSession(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* reference,
    _Out_   struct GraphicsSessionSlot**     sessionOut);

/**
 * @brief Close a resolved session while preserving failed cleanup for retry.
 * Once nothing of the session is left, it revokes the token of the session
 * handle, once.
 * @param service Live core on its serialized executor.
 * @param session Active or closing table entry, previously authenticated.
 * @return OS_EOK after all contexts are released, or first backend error.
 */
oserr_t
GraphicsCloseSessionSlot(
    _InOut_ struct GraphicsService*     service,
    _InOut_ struct GraphicsSessionSlot* session);

/**
 * @brief Release backend state before making a context table slot reusable.
 * @param service Live core on its serialized executor.
 * @param session Session containing the context.
 * @param context Active or closing entry, never a free slot.
 * @return OS_EOK or backend error with the entry preserved for retry.
 */
oserr_t
GraphicsReleaseContextSlot(
    _InOut_ struct GraphicsService*     service,
    _InOut_ struct GraphicsSessionSlot* session,
    _InOut_ struct GraphicsContextSlot* context);

/**
 * @brief Resolve context coordinates within a previously authenticated session.
 * @param service Serialized core.
 * @param session Resolved session.
 * @param reference Untrusted typed reference.
 * @param contextOut Receives an active or closing context on success.
 * @return OS_EOK or OS_ENOENT.
 */
oserr_t
GraphicsFindContext(
    _In_    struct GraphicsService*         service,
    _In_    struct GraphicsSessionSlot*     session,
    _In_    const struct GraphicsObjectRef* reference,
    _Out_   struct GraphicsContextSlot**    contextOut);

/**
 * @brief Number of mapping table entries in each session.
 * A buffer can have at most one bound mapping for now, so a session never needs
 * more mapping entries than buffer entries. This is the only place that decides
 * the size of the mapping table. The same rule lets a buffer point to its one
 * bound mapping (GraphicsBufferSlot.Mapping).
 * @param service Core with its limits set.
 * @return The number of mapping entries per session.
 */
static inline uint32_t
__GraphicsMappingCapacity(
    _In_    const struct GraphicsService* service)
{
    return service->Info.Resources.MaxBuffers;
}

/**
 * @brief Number of wait table entries in each session.
 * A wait is only worth keeping while a job is pending, and a session has at
 * most MaxJobs pending jobs, session jobs included, because they use the same
 * job table. A wait on jobs by request ID is kept only while one of those jobs
 * is pending too, and it names no job entry, so it keeps none taken. A client
 * that waits for each of its jobs from its own thread therefore fits. More waits than that are possible on the same
 * completions, up to this bound. A full table answers OS_EBUSY at once, and the
 * client can poll instead. The table is per session, so one client cannot use
 * up the waits of another. This is the only place that decides the size of the
 * wait table.
 * @param service Core with its limits set.
 * @return The number of wait entries per session. Zero without buffers.
 */
static inline uint32_t
__GraphicsWaitCapacity(
    _In_    const struct GraphicsService* service)
{
    return service->Info.Resources.MaxJobs;
}

/**
 * @brief Tell whether the storage backend can export client views.
 * Client view callbacks are optional and sit in the storage table, which a
 * context-only service does not have.
 * @param service Core with its backend set.
 * @return True when the storage table has client view callbacks.
 */
static inline bool
__GraphicsHasClientViews(
    _In_    const struct GraphicsService* service)
{
    return service->Backend.Storage != NULL && service->Backend.Storage->ClientViews != NULL;
}

/**
 * @brief Tell whether the service keeps progress records (feature bit 4).
 * A record is made at a session's first import, and its read-only token comes
 * from the client view callbacks, so both callbacks are needed.
 * @param service Core with its backend set.
 * @return True when the storage table has an Import callback and client view
 *         callbacks.
 */
static inline bool
__GraphicsHasProgressRecords(
    _In_    const struct GraphicsService* service)
{
    return __GraphicsHasClientViews(service) && service->Backend.Storage->Import != NULL;
}

#endif
