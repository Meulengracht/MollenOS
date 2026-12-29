/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_PROTOCOL_V3D_H__
#define __GRAPHICS_PROTOCOL_V3D_H__

#include <ddk/graphics/protocol.h>
#include <ctt_graphics_v3d_service.h>

/**
 * Request handlers of a V3D extension library.
 *
 * graphics-common registers the graphics_v3d protocol together with the common
 * one, so every service answers V3D requests. For each request it first
 * authenticates the caller. What happens next depends on whether handlers are
 * attached:
 * - Without handlers, it checks the session and answers OS_ENOTSUPPORTED, and
 *   get_device reports extension version 0.
 * - With handlers, it passes the request to them, and get_device reports
 *   their Version.
 * The V3D library (modules/graphics/v3d) supplies the handlers. graphics-common
 * only knows this table, never the library.
 *
 * Both handlers run on the serialized executor, after the caller has been
 * authenticated, and before the reply is sent. graphics-common sends the reply
 * with the status a handler returns. It sends an empty reply on any error, so
 * a handler may leave its outputs half filled when it fails.
 *
 * Version: The extension version that get_device reports. Nonzero.
 * DescribeGpu: Answers describe_gpu. version is the version the client asked
 *              for. infoOut is zeroed before the call.
 * SubmitCommandList: Answers submit_cl. commands is the decoded wire structure
 *                    and is valid only during the call. completionOut is
 *                    copied into the reply on OS_EOK.
 */
struct GraphicsV3dHandlers {
    uint32_t Version;
    oserr_t (*DescribeGpu)(
        _In_    void*                            extension,
        _In_    struct GraphicsService*          service,
        _In_    const struct GraphicsCaller*     caller,
        _In_    const struct GraphicsSessionRef* session,
        _In_    uint32_t                         version,
        _Out_   struct ctt_graphicsv3dinfo*      infoOut);
    oserr_t (*SubmitCommandList)(
        _In_    void*                                    extension,
        _In_    struct GraphicsService*                  service,
        _In_    const struct GraphicsCaller*             caller,
        _In_    const struct GraphicsSessionRef*         session,
        _In_    uint32_t                                 version,
        _In_    const struct GraphicsObjectRef*          context,
        _In_    uint64_t                                 requestId,
        _In_    const struct ctt_graphicsv3dcommandlist* commands,
        _Out_   struct GraphicsObjectRef*                completionOut);
};

/**
 * @brief Let a V3D extension answer the V3D requests of an attached service.
 * Call it after GraphicsProtocolAttach. The core must have been created with
 * the V3D backend kind, so the device description reports the V3D backend
 * together with the extension version.
 * @param server The server passed to GraphicsProtocolAttach.
 * @param handlers Handler table, kept valid until detach.
 * @param extension Handler state, passed back to every handler call.
 * @return OS_EOK, OS_ENOENT when this server is not attached, OS_EBUSY when
 *         handlers are already attached, or OS_EINVALPARAMS for an incomplete
 *         table or a core of another backend kind.
 */
oserr_t
GraphicsProtocolAttachV3d(
    _In_ gracht_server_t*                  server,
    _In_ const struct GraphicsV3dHandlers* handlers,
    _In_ void*                             extension);

/**
 * @brief Stop passing V3D requests to the extension.
 * Afterwards the service answers V3D requests as one without the extension.
 * GraphicsProtocolDetach also does this, so a module may skip it at shutdown.
 * @param server The attached server.
 * @return OS_EOK, or OS_ENOENT when this server is not attached or has no
 *         V3D handlers.
 */
oserr_t
GraphicsProtocolDetachV3d(
    _In_ gracht_server_t* server);

#endif
