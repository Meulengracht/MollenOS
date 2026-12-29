/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_BUFFER_H__
#define __GRAPHICS_BUFFER_H__

#include <ddk/graphics/service.h>

/** A buffer reference describes private storage, not a GPU address or mapping. */
struct GraphicsBufferInfo {
    uint64_t Size;
    uint32_t PendingUses;
};

/**
 * @brief Check that a byte range lies inside a buffer, without integer wrap.
 * Typed extensions use this in Prepare to check the ranges in their commands.
 * @param size Size of the buffer in bytes.
 * @param offset First byte of the range.
 * @param length Number of bytes in the range. Zero is never valid.
 * @return True when the whole range fits inside the buffer.
 */
bool
GraphicsBufferRangeValid(
    _In_    uint64_t size,
    _In_    uint64_t offset,
    _In_    uint64_t length);

/**
 * @brief Allocate zeroed private storage with a recoverable creation result.
 * @param service Serialized core with storage callbacks and nonzero limits.
 * @param caller Authenticated caller.
 * @param session Active session reference.
 * @param creationId Nonzero increasing buffer creation ID, separate from contexts.
 * @param size Nonzero byte size within both buffer and session limits.
 * @param bufferOut Receives the typed reference; unchanged on error.
 * @return OS_EOK, reference/limit error, or backend allocation error. Identical
 *         live retries return the same buffer. Changed retries are EPROTOCOL,
 *         and so is a retry with the ID of an imported buffer.
 */
oserr_t
GraphicsBufferCreate(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* session,
    _In_    uint64_t                         creationId,
    _In_    uint64_t                         size,
    _Out_   struct GraphicsObjectRef*        bufferOut);

/**
 * @brief Attach storage that another process shared through a grant token as
 *        a buffer of the session, with a recoverable result like create.
 * The buffer works like a created one afterwards: it can be mapped, named by
 * jobs, waited for and released. It has no client view. Its storage is not
 * zeroed. Releasing it lets go of the attachment once no job and no mapping
 * uses it, and the other process keeps its storage.
 * @param service Serialized core with an Import callback in its storage table.
 * @param caller Authenticated caller.
 * @param session Active session reference.
 * @param creationId Nonzero increasing ID from the sequence of create_buffer.
 * @param token Token from the other process, already converted from the wire.
 *              Only the storage's Import callback hands it to the kernel.
 * @param bufferOut Receives the typed reference. Unchanged on error.
 * @param sizeOut Receives the size in bytes, the token length. Unchanged on
 *                error.
 * @return OS_EOK, OS_ENOTSUPPORTED without an Import callback, OS_EBUSY while
 *         the session closes or when the buffer table or the session bytes are
 *         used up, OS_EINVALPARAMS for a zero ID, a token that is not an SHM
 *         token or a length of zero or above MaxBufferBytes, a reference or
 *         authentication error, or the error of Import or of making the
 *         session's progress record. A token whose export ID has a live
 *         import in any session of the service returns OS_EBUSY. An import
 *         stays live until its storage is destroyed. A retry with the same
 *         ID and the same token (export ID and secret) returns the same buffer
 *         without attaching again. A retry with another token, or with the ID
 *         of a created buffer, returns OS_EPROTOCOL. A released buffer or an
 *         ID that made nothing returns OS_ENOENT. A failed import uses up no
 *         ID and leaves no buffer behind. A progress record that was made
 *         for it stays with the session until the session closes.
 */
oserr_t
GraphicsBufferImport(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* session,
    _In_    uint64_t                         creationId,
    _In_    const GrantToken_t*              token,
    _Out_   struct GraphicsObjectRef*        bufferOut,
    _Out_   uint64_t*                        sizeOut);

/**
 * @brief Query storage size and accepted uses after authenticating the session.
 * @param service Serialized core.
 * @param caller Authenticated caller.
 * @param session Session containing the buffer.
 * @param buffer Public buffer reference.
 * @param infoOut Receives current information; unchanged on error.
 * @return OS_EOK or reference/authentication error.
 */
oserr_t
GraphicsBufferQuery(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* session,
    _In_    const struct GraphicsObjectRef*  buffer,
    _Out_   struct GraphicsBufferInfo*       infoOut);

/**
 * @brief Remove a public buffer reference without interrupting accepted work.
 * @param service Serialized core.
 * @param caller Authenticated caller.
 * @param session Session containing the buffer.
 * @param buffer Public reference, invalid immediately on success.
 * @return OS_EOK or lookup error. Deferred destruction is retried by Collect;
 *         pending jobs keep storage valid and charged against the session quota.
 *         A client view token of the buffer is revoked here. If Revoke fails, the
 *         token and the storage stay, and Collect tries the revoke again.
 */
oserr_t
GraphicsBufferRelease(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* session,
    _In_    const struct GraphicsObjectRef*  buffer);

/**
 * @brief Copy a bounded range after all accepted uses have ended.
 * @param service Serialized core; storage callbacks bracket actual CPU access.
 * @param caller Authenticated caller.
 * @param session Active session containing the buffer.
 * @param buffer Public buffer reference.
 * @param offset First byte; the complete range must fit without arithmetic wrap.
 * @param bytesOut Destination with room for length bytes. An End error may
 *                 follow a completed copy; protocol adapters clear error replies.
 * @param length Nonzero byte count.
 * @return OS_EOK, OS_EBUSY while jobs reference the buffer, prior writer failure,
 *         range/reference error, or storage error. No wait occurs on the executor.
 */
oserr_t
GraphicsBufferRead(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* session,
    _In_    const struct GraphicsObjectRef*  buffer,
    _In_    uint64_t                         offset,
    _Out_   void*                            bytesOut,
    _In_    size_t                           length);

/**
 * @brief Copy CPU bytes using the same access rules as GraphicsBufferRead.
 * @param service Serialized core.
 * @param caller Authenticated caller.
 * @param session Active session containing the buffer.
 * @param buffer Public buffer reference.
 * @param offset First byte in the validated range.
 * @param bytes Source bytes, valid until return.
 * @param length Nonzero byte count; a full-buffer overwrite replaces bad contents.
 * @return OS_EOK or access/reference/storage error. An End error may follow a
 *         completed copy. The core keeps access protected and retries only End;
 *         callers must not infer that the copy did not occur.
 */
oserr_t
GraphicsBufferWrite(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* session,
    _In_    const struct GraphicsObjectRef*  buffer,
    _In_    uint64_t                         offset,
    _In_    const void*                      bytes,
    _In_    size_t                           length);

#endif
