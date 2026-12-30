/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_SHM_STORAGE_H__
#define __GRAPHICS_SHM_STORAGE_H__

#include <ddk/graphics/execution.h>
#include <os/types/handle.h>

// Declared in ddk/dma/dma.h. Only device storage needs it.
struct DMAContext;

/**
 * @brief Return storage callbacks using Vali SHM and explicit CPU access sessions.
 * Storage is ordinary SHM, committed and zeroed, rounded up to whole pages. It
 * has no SHM_PRIVATE flag and no key, so only a grant token that the service
 * issues can share it. The service keeps one CPU mapping of it for its life.
 * The service's access sessions cover the whole buffer and never wait on the
 * executor. BeginCpu returns a pointer for the service only. It returns
 * OS_EBUSY while a client holds conflicting CPU access through its client view.
 * The table includes client view callbacks. Export creates a reusable token for the
 * whole storage, bound to the receiver's security group. Revoke revokes it.
 * The table also imports storage from a grant token of another process
 * (Import): it attaches the token and maps all of it for reading and writing
 * for the life of the buffer. The token must have read and write access and
 * cover whole pages. Destroy releases the attachment. The other process
 * keeps its storage, and the kernel keeps the pages while any mapping of
 * them exists. An imported storage has the CPU cache policy the other
 * process gave it, which the service cannot see.
 * The device argument is ignored. Link graphics-shm.
 *
 * Create of this table makes plain SHM with the cache policy of ordinary
 * memory. It is for backends without a device, such as the test backends.
 * A hardware backend whose device does not see the CPU cache must create its
 * storage with GraphicsShmDeviceStorageCreate instead. It uses this table with
 * its own Create callback, which calls that function, and keeps the other
 * callbacks.
 *
 * The table states GraphicsClientViewAccessCallsNeeded: a client must open
 * CPU access on its view around every access, so the service reports no
 * feature bit 3. A backend that creates its storage through
 * GraphicsShmDeviceStorageCreate may change that value in its own copy (see
 * enum GraphicsClientViewAccessCalls).
 * @return Static callback table.
 */
const struct GraphicsStorageOps*
GraphicsShmStorageOperations(void);

/**
 * @brief Create the storage of one buffer through the DMA context of the
 *        backend's device, for the Create callback of a hardware backend.
 * The storage is the same kind of object as the one Create of
 * GraphicsShmStorageOperations returns: zeroed, rounded up to whole pages,
 * mapped into the service for its whole life and shareable only through a
 * grant token. Every callback of that table works on it. The kernel takes the
 * CPU cache policy from the context (DMACreateStorage in ddk/dma/dma.h): on a
 * device that does not see the CPU cache, every CPU mapping of the storage,
 * the service's own and every client view, is uncached. Then the device
 * uses of a job do no cache work. Map the storage for the device with
 * GraphicsShmStorageHandle and DMAMapSHMPersistent, and unmap it before
 * Destroy, as for plain SHM storage.
 * @param context Open DMA context of the device that will use the storage.
 * @param size Size of the buffer in bytes.
 * @param storageOut Receives the storage object. Unchanged on failure.
 * @return OS_EOK, OS_EINVALPARAMS for a size of zero or one past the 32-bit
 *         length of a grant token, OS_EOOM, or the error of DMACreateStorage.
 *         On failure nothing is created.
 */
oserr_t
GraphicsShmDeviceStorageCreate(
    _In_  struct DMAContext* context,
    _In_  uint64_t           size,
    _Out_ void**             storageOut);

/**
 * @brief Return the SHM handle of one storage object of these callbacks.
 * A hardware backend uses it to map the storage for its device, for example
 * with DMAMapSHMPersistent. The handle is the service's own attachment of the
 * storage. The caller must not release it, map it or change it in any other
 * way. It stays valid until Destroy of the storage has succeeded.
 * @param storage A storage object that Create of GraphicsShmStorageOperations
 *                returned.
 * @return The SHM handle of the storage.
 */
const OSHandle_t*
GraphicsShmStorageHandle(
    _In_    const void* storage);

#endif
