/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_BACKEND_H__
#define __GRAPHICS_BACKEND_H__

#include <graphics/types.h>
#include <graphics/execution.h>

/**
 * Context callbacks run on the same serialized executor as the core. They must
 * not call back into the core or wait for another request on that executor.
 * Create returns an independent backend context on success and cleans up its
 * partial work on failure. Destroy returns success only after the context can
 * be freed; failure keeps it valid for another attempt. Slow hardware cleanup
 * must return OS_EBUSY and advance through the module's event loop.
 *
 * execution.h holds the storage, job and GPU memory callbacks, and the proposed
 * recovery callbacks. Context callbacks must not hide unrelated hardware
 * operations behind flags or become a generic ioctl entry point.
 */
struct GraphicsContextOps {
    oserr_t (*Create)(
        _In_  void*    device,
        _In_  uint32_t flags,
        _Out_ void**   contextOut);
    oserr_t (*Destroy)(
        _In_    void* device,
        _InOut_ void* context);
};

/**
 * The module keeps these callbacks and device state valid until core teardown.
 * Memory is optional and needs Storage. Leave it NULL for a backend without GPU
 * mappings.
 */
struct GraphicsBackend {
    const struct GraphicsContextOps* Contexts;
    void*                            Device;
    const struct GraphicsStorageOps* Storage;
    const struct GraphicsJobOps*     Jobs;
    const struct GraphicsMemoryOps*  Memory;
};

#endif
