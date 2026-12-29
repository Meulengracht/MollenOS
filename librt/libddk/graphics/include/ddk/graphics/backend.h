/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_BACKEND_H__
#define __GRAPHICS_BACKEND_H__

#include <ddk/graphics/types.h>
#include <ddk/graphics/execution.h>
#include <os/types/grants.h>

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
 * The session handle of one session (docs/display-session-end-design.md).
 * The module makes a resource with the kernel's handle service calls for each
 * session, and the client holds the only reference to it. When the client
 * closes that reference, or its process ends, the kernel reports the ID of
 * the resource to the module, which calls GraphicsServiceSessionHandleClosed.
 * ResourceId: The ID of the resource. The kernel never gives it to another
 *             resource.
 * Token: The single-use grant token of the resource for the client, sent in
 *        the reply of open. Its ControlHandleID names it for Revoke.
 */
struct GraphicsSessionHandle {
    uuid_t       ResourceId;
    GrantToken_t Token;
};

/**
 * Makes and ends session handles. The module supplies them, because the core
 * makes no OS call for them itself. Both calls are required. They run on the
 * same serialized executor as the core and must not wait.
 *
 * Create makes a resource, a single-use token for it that only the security
 * group principal can import, and then closes the module's own first
 * reference. From then on the token holds the resource until the client
 * imports it or the token is revoked. On failure it leaves nothing behind
 * and handleOut unchanged. The error is the answer to open.
 *
 * Revoke revokes the token of a handle when its session ends. A token that
 * was never imported then lets go of the resource, and the kernel reports its
 * ID. A token the client imported is used up: the revoke only frees the
 * token, and the client's reference stays as it is. The core calls it once
 * for each handle and logs a failure.
 */
struct GraphicsSessionHandleOps {
    oserr_t (*Create)(
        _In_  void*                         context,
        _In_  uint64_t                      principal,
        _Out_ struct GraphicsSessionHandle* handleOut);
    oserr_t (*Revoke)(
        _In_ void*                               context,
        _In_ const struct GraphicsSessionHandle* handle);
    void* Context;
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
