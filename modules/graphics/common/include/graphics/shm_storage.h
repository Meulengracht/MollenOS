/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_SHM_STORAGE_H__
#define __GRAPHICS_SHM_STORAGE_H__

#include <graphics/execution.h>
#include <os/types/handle.h>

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
 * The device argument is ignored. Link graphics-shm.
 * @return Static callback table.
 */
const struct GraphicsStorageOps*
GraphicsShmStorageOperations(void);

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
