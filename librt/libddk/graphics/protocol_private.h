/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_PROTOCOL_PRIVATE_H__
#define __GRAPHICS_PROTOCOL_PRIVATE_H__

#include <ddk/graphics/protocol.h>
#include <ctt_graphics_service_server.h>

/** Local call state prevents handlers from consulting global state after lookup. */
struct GraphicsRequest {
    struct GraphicsService* Service;
    struct GraphicsCaller   Caller;
};

/**
 * @brief Authenticate a request against the attached server before core access.
 * @param message Received request.
 * @param requestOut Receives the core and authenticated caller on success.
 * @return OS_EOK or OS_EPERMISSIONS.
 */
oserr_t
GraphicsRequestBegin(
    _In_ const struct gracht_message* message,
    _Out_ struct GraphicsRequest* requestOut);

/**
 * @brief Find the core attached to a server.
 * @param server Server given by a module.
 * @return The attached core, or NULL when this server is not the attached one.
 */
struct GraphicsService*
GraphicsProtocolService(
    _In_ const gracht_server_t* server);

/**
 * @brief Forget the attached V3D extension. Called by GraphicsProtocolDetach
 *        and GraphicsProtocolDetachV3d. Harmless when none is attached.
 */
void
GraphicsV3dRequestsReset(void);

/**
 * @brief Version of the attached V3D extension, for get_device.
 * @return The extension's version, or zero when no extension is attached.
 */
uint32_t
GraphicsV3dRequestsVersion(void);

/**
 * @brief Allocate one place for a kept wait request per wait table entry.
 * Called at attach, before any request can arrive.
 * @param service Core whose wait indexes the places follow.
 * @return OS_EOK or OS_EOOM, with nothing allocated on failure.
 */
oserr_t
GraphicsWaitRepliesCreate(
    _In_ struct GraphicsService* service);

/**
 * @brief Free the places of kept wait requests at detach.
 * Answer every wait first. A request still held here is logged and dropped.
 */
void
GraphicsWaitRepliesDestroy(void);

/**
 * @brief Tell whether a wait request fits in the place for a kept request.
 * Check this before the core registers the wait, because a registered wait
 * must be kept.
 * @param message Received wait request.
 * @return True when the request can be kept.
 */
bool
GraphicsWaitRequestFits(
    _In_ const struct gracht_message* message);

/**
 * @brief Keep a wait request until its wait has finished.
 * @param message Received request. Its bytes are copied, so the caller may reuse it.
 * @param waitIndex Index the core returned with OS_EINPROGRESS. Its place is
 *                  free, because the core frees an entry only together with it.
 * @return OS_EOK, or OS_EUNKNOWN (logged) when the index has no free place.
 *         That only happens when the rule above is broken. The caller then
 *         undoes the registration with GraphicsWaitDrop.
 */
oserr_t
GraphicsWaitRepliesKeep(
    _In_ struct gracht_message* message,
    _In_ uint32_t               waitIndex);

/**
 * @brief Take the answer of every finished wait from the core and reply to it.
 * Each kept request is answered at most once and freed exactly once. When the
 * client disconnected, the request is freed without a reply. Call this after
 * every call that can end waits: progress, completion and buffer release,
 * session close, disconnect and detach.
 */
void
GraphicsWaitRepliesAnswer(void);

/**
 * @brief Count the wait requests kept for a later reply.
 * For diagnostics and tests. It is zero when every wait has been answered.
 * @return Number of kept requests.
 */
uint32_t
GraphicsWaitRepliesHeld(void);

/**
 * @brief Copy session coordinates without depending on C struct padding.
 * @param reference Decoded wire value; core lookup still validates it.
 * @return Native value, containing no new authority or added reference.
 */
static inline struct GraphicsSessionRef
__GraphicsSessionFromWire(
    _In_ const struct ctt_graphicssessionref* reference)
{
    struct GraphicsSessionRef native = {
        .DeviceGeneration = reference->DeviceGeneration,
        .Slot = reference->Slot,
        .Generation = reference->Generation
    };
    return native;
}

/**
 * @brief Copy typed object coordinates for validation by the core.
 * @param reference Decoded wire value; no pointer is interpreted here.
 * @return Native reference value, with the original type and generation.
 */
static inline struct GraphicsObjectRef
__GraphicsObjectFromWire(
    _In_ const struct ctt_graphicsobjectref* reference)
{
    struct GraphicsObjectRef native = {
        .Slot = reference->Slot,
        .Generation = reference->Generation,
        .Type = reference->Type
    };
    return native;
}

/**
 * @brief Copy a typed object reference into its wire form.
 * @param reference Native reference produced by the core.
 * @return Wire value with the same slot, generation and type.
 */
static inline struct ctt_graphicsobjectref
__GraphicsObjectToWire(
    _In_ const struct GraphicsObjectRef* reference)
{
    struct ctt_graphicsobjectref wire = {
        .Slot = reference->Slot,
        .Generation = reference->Generation,
        .Type = reference->Type
    };
    return wire;
}

#endif
