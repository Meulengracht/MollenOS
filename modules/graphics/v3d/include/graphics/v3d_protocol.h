/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_V3D_PROTOCOL_H__
#define __GRAPHICS_V3D_PROTOCOL_H__

#include <graphics/v3d.h>
#include <gracht/server.h>

/**
 * @brief Answer the graphics_v3d requests of an attached service with this
 *        extension. Call it after GraphicsProtocolAttach. From then on
 *        get_device reports extension version GRAPHICS_V3D_VERSION.
 * @param server The server passed to GraphicsProtocolAttach.
 * @param extension The extension, kept valid until detach.
 * @return OS_EOK, or the error of GraphicsProtocolAttachV3d: OS_ENOENT when
 *         the server is not attached, OS_EBUSY when an extension already is,
 *         or OS_EINVALPARAMS when the core is not of the V3D backend kind.
 */
oserr_t
GraphicsV3dProtocolAttach(
    _In_ gracht_server_t*    server,
    _In_ struct GraphicsV3d* extension);

/**
 * @brief Stop answering graphics_v3d requests with this extension. The
 *        service then answers them as one without the extension.
 * @param server The attached server.
 * @return OS_EOK, or OS_ENOENT when the server or the extension is not attached.
 */
oserr_t
GraphicsV3dProtocolDetach(
    _In_ gracht_server_t* server);

#endif
