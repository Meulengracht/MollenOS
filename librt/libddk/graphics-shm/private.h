/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * What the two files of the SHM storage library share.
 * - storage.c: the storage callbacks, the creation of plain SHM storage and
 *   the import of storage from a grant token.
 * - device_storage.c: the creation of storage through a device's DMA
 *   context, for a backend that has one.
 * Both kinds of storage are ordinary SHM and use the same record, so every
 * callback after Create treats them the same.
 */
#ifndef __GRAPHICS_SHM_PRIVATE_H__
#define __GRAPHICS_SHM_PRIVATE_H__

#include <ddk/graphics/shm_storage.h>
#include <os/shm.h>

/**
 * Where the service's own use of one buffer's storage stands.
 * Idle: No CPU access of the service is active.
 * Active: The kernel granted CPU access, and End has not succeeded yet.
 * Closing: Destroy has started. SHMRelease may have partly unmapped the
 *          storage on failure, so only Destroy may run again.
 */
enum GraphicsShmBufferState {
    GraphicsShmBufferIdle,
    GraphicsShmBufferActive,
    GraphicsShmBufferClosing
};

/**
 * One buffer's SHM storage. The mapping and the access session have different
 * lifetimes. Ending CPU access never unmaps the bytes.
 * Handle: The service's attachment. It is mapped for the life of the buffer.
 *         For imported storage it is the attachment of the token.
 * Access: The service's reusable kernel CPU access session, opened on first use.
 * Size: Size of the buffer in bytes, as given to Create, or the token length
 *       for imported storage.
 * Capacity: Size of the SHM storage, Size rounded up to whole pages. A client
 *           view token covers all of it, because CPU mappings cover whole
 *           pages.
 */
struct GraphicsShmBuffer {
    OSHandle_t                  Handle;
    struct SHMAccessSession     Access;
    size_t                      Size;
    size_t                      Capacity;
    enum GraphicsShmBufferState State;
};

/**
 * @brief Allocate the record of one buffer, with Size and Capacity set and
 *        no storage yet. The caller creates the storage into Handle, and
 *        frees the record with free() when that fails.
 * @param size Size of the buffer in bytes, as given to Create.
 * @param bufferOut Receives the record.
 * @return OS_EOK, OS_EINVALPARAMS when the size is zero or the rounded size
 *         does not fit size_t or the 32-bit length of a grant token, or
 *         OS_EOOM.
 */
oserr_t
GraphicsShmBufferAllocate(
    _In_  uint64_t                  size,
    _Out_ struct GraphicsShmBuffer** bufferOut);

#endif //!__GRAPHICS_SHM_PRIVATE_H__
