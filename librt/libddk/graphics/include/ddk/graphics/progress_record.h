/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_PROGRESS_RECORD_H__
#define __GRAPHICS_PROGRESS_RECORD_H__

#include <ddk/graphics/service.h>
#include <os/types/grants.h>

/**
 * Progress records (feature bit 4, R1 and R2 of
 * docs/display-render-wait-design.md).
 *
 * The service makes one record for each session, just before the session's
 * first import (import_buffer). The record is one page of storage from the
 * storage callbacks. Its layout is GraphicsProgressRecord_t in
 * ddk/graphics/progress_record_layout.h. Only the service writes it: AcceptedThrough
 * before it answers an accepted job, EndedThrough after each progress pass,
 * and State when the service stops or the session has closed. EndedThrough
 * tells exactly what wait_jobs would answer.
 *
 * Another session, such as the display module's own one, asks for the
 * record with the grant token of a buffer that a session of the service
 * imported (open_progress). It gets a read-only token that only its own
 * security group can attach. Each reader session gets a token of its own,
 * and the same one again on a repeat. The token is revoked when the reader's
 * session closes, or when the record goes away with the importing session.
 * Mappings that a reader already made stay valid after a revoke, and the
 * kernel keeps the page while they exist.
 *
 * What open_progress protects: a reader gets a view that it cannot write,
 * from the service itself, so no client can hand it a record of its own
 * making. What it does not protect: the service finds the import by the
 * token's export ID and compares the secret, but the kernel gives every
 * token the same secret today (the TODO in kernel/handles/grants.c). So a
 * session that guesses an export ID gets a read-only view of the progress of
 * the session that imported it. The record holds request IDs and a state,
 * nothing else.
 */

/**
 * @brief Give the caller a read-only token for the progress record of the
 *        session that imported a buffer from imageToken.
 * The rules apply in this order: the session lookup and its authentication,
 * OS_ENOTSUPPORTED without feature bit 4, OS_EBUSY for a closing session or a
 * stopping service, then OS_ENOENT when no session of the service has a live
 * import of the token. An import is live while its buffer has storage, also
 * after the client released it and a job or a mapping still keeps it. The
 * export ID finds the import, and the secret must match too.
 * @param service Serialized core.
 * @param caller Authenticated caller, the reader.
 * @param session The reader's own session.
 * @param imageToken The token the importing session imported, converted
 *                   from the wire. Only its export ID and secret are read.
 * @param recordOut Receives the read-only token for the record. Its receiver
 *                  is the caller's principal, its access read only, and it
 *                  covers the whole storage of the record. Unchanged on
 *                  error.
 * @param sessionGenerationOut Receives the generation of the importing
 *                             session, the value SessionGeneration of the
 *                             record holds. Unchanged on error.
 * @return OS_EOK, OS_ENOTSUPPORTED, OS_EBUSY, OS_ENOENT, a lookup or
 *         authentication error, or the error of Export with nothing kept.
 *         A repeat by the same session returns the same token without a new
 *         export.
 */
oserr_t
GraphicsOpenProgress(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* session,
    _In_    const GrantToken_t*              imageToken,
    _Out_   GrantToken_t*                    recordOut,
    _Out_   uint64_t*                        sessionGenerationOut);

#endif //!__GRAPHICS_PROGRESS_RECORD_H__
