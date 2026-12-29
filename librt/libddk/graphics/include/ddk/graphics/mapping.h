/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_MAPPING_H__
#define __GRAPHICS_MAPPING_H__

#include <ddk/graphics/service.h>

/**
 * A mapping binds one whole buffer into the device's GPU address space. The
 * backend picks the address, and it stays the same for as long as the mapping
 * exists. A bound mapping keeps the buffer's storage alive, even after the
 * buffer's own reference has been released.
 *
 * Address: First GPU address of the mapping. Never zero.
 * Length: Number of mapped bytes. This is the size of the buffer.
 * Buffer: The buffer reference given when the mapping was created. It stops
 *         resolving once that buffer is released, while the mapping stays valid.
 */
struct GraphicsMappingInfo {
    uint64_t                 Address;
    uint64_t                 Length;
    struct GraphicsObjectRef Buffer;
};

/**
 * @brief Bind a buffer into the GPU address space, or return the result of an
 *        earlier identical request.
 * @param service Serialized core with memory callbacks.
 * @param caller Authenticated caller.
 * @param session Active session reference.
 * @param creationId Nonzero increasing mapping creation ID. Mappings use their
 *                   own sequence, separate from buffers and contexts.
 * @param buffer Public buffer reference in the same session. The buffer must not
 *               already have a bound mapping.
 * @param mappingOut Receives the typed mapping reference. Unchanged on error.
 * @param infoOut Receives the address, length and buffer. Unchanged on error.
 * @return OS_EOK, OS_ENOTSUPPORTED without memory callbacks, OS_EBUSY while the
 *         session closes or the buffer is already mapped, a reference error, or
 *         the backend Bind error. An identical retry of a live create returns the
 *         same reference and information. A retry with another buffer returns
 *         OS_EPROTOCOL. An old or released ID returns OS_ENOENT. A failed create
 *         uses no ID and leaves nothing bound.
 */
oserr_t
GraphicsMappingCreate(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* session,
    _In_    uint64_t                         creationId,
    _In_    const struct GraphicsObjectRef*  buffer,
    _Out_   struct GraphicsObjectRef*        mappingOut,
    _Out_   struct GraphicsMappingInfo*      infoOut);

/**
 * @brief Read the address, length and buffer of a mapping.
 * @param service Serialized core.
 * @param caller Authenticated caller.
 * @param session Session containing the mapping.
 * @param mapping Public mapping reference.
 * @param infoOut Receives the mapping information. Unchanged on error.
 * @return OS_EOK, OS_ENOTSUPPORTED without memory callbacks, or a reference or
 *         authentication error.
 */
oserr_t
GraphicsMappingQuery(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* session,
    _In_    const struct GraphicsObjectRef*  mapping,
    _Out_   struct GraphicsMappingInfo*      infoOut);

/**
 * @brief Remove a public mapping reference and unbind the mapping when possible.
 * @param service Serialized core.
 * @param caller Authenticated caller.
 * @param session Session containing the mapping.
 * @param mapping Public reference. It is invalid as soon as this call succeeds.
 * @return OS_EOK, OS_ENOTSUPPORTED without memory callbacks, or a reference or
 *         authentication error. OS_EOK does not mean the mapping is unbound. If
 *         the backend Unbind fails, the address stays bound and reserved, and
 *         GraphicsServiceCollect tries again later.
 */
oserr_t
GraphicsMappingRelease(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* session,
    _In_    const struct GraphicsObjectRef*  mapping);

#endif
