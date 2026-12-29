/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_CLIENT_VIEW_H__
#define __GRAPHICS_CLIENT_VIEW_H__

#include <ddk/graphics/service.h>

/**
 * A client view lets a client map the storage of a buffer it holds into its own
 * address space. The service hands out a grant token for the storage. Only the
 * client that asked can attach the token, and only with the access it asked
 * for. The client keeps its mapping for as long as it likes. Around each read
 * or write it opens CPU access on its own attachment (SHMAccessBeginCpu and
 * SHMAccessEndCpu). The kernel keeps that access apart from the service's own
 * access to the same storage, so the service needs no message per access.
 *
 * Token: Grant token for the whole storage of the buffer. Its length can be
 *        larger than Size, because CPU mappings cover whole pages. The extra
 *        bytes start as zero, and the service never reads them.
 * Size: Size of the buffer in bytes, as given at creation.
 */
struct GraphicsClientView {
    GrantToken_t Token;
    uint64_t     Size;
};

/**
 * @brief Export a client view of a buffer, or return the client view exported earlier.
 * @param service Serialized core with client view callbacks in its storage table.
 * @param caller Authenticated caller. The token is bound to its principal.
 * @param session Active session reference.
 * @param buffer Public buffer reference in the same session.
 * @param access Read only, or read and write.
 * @param clientViewOut Receives the token and the buffer size. Unchanged on error.
 * @return OS_EOK, OS_ENOTSUPPORTED without client view callbacks or for an
 *         imported buffer (the client maps the token it imported), OS_EBUSY while the
 *         session closes, OS_EINVALPARAMS for an unknown access, a reference
 *         or authentication error, or the backend Export error. A buffer has
 *         at most one client view. A later call with the same access returns the same
 *         token and creates nothing new. A later call with another access
 *         returns OS_EPROTOCOL. A failed export leaves nothing behind.
 *         The token is revoked when the buffer's public reference is released,
 *         also through session close or disconnect. Mappings that the client
 *         made before that stay valid.
 */
oserr_t
GraphicsBufferExportClientView(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* session,
    _In_    const struct GraphicsObjectRef*  buffer,
    _In_    enum GraphicsClientViewAccess    access,
    _Out_   struct GraphicsClientView*       clientViewOut);

#endif
