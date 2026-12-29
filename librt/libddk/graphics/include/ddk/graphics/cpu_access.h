/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_CPU_ACCESS_H__
#define __GRAPHICS_CPU_ACCESS_H__

#include <ddk/graphics/buffer.h>

/**
 * Local view for one explicit CPU interval. Address covers Length bytes and may
 * be used only with the requested mode. Stop using it before the first End call,
 * even if End fails. Copying this value does not add a reference. Never send the
 * pointer or this structure over IPC; this is a service-local API.
 */
struct GraphicsCpuView {
    struct GraphicsObjectRef Access;
    void* Address;
    size_t Length;
};

/**
 * @brief Begin nonblocking CPU access independently of the persistent mapping.
 * @param service Serialized core; callers must not reenter it from callbacks.
 * @param caller Authenticated identity used to resolve the buffer's session.
 * @param session Active session containing the buffer.
 * @param buffer Public buffer reference.
 * @param offset First byte in the buffer.
 * @param length Nonzero byte count. Overwrite requires the entire buffer.
 * @param mode Read, read/write, or full overwrite intent.
 * @param viewOut Receives the local view and typed end token; unchanged on error.
 * @return OS_EOK, OS_EBUSY for pending work/access, reference/range error, prior
 *         writer failure, or backend begin error. A failed begin returns no view.
 *         Internal cleanup may still need progress if ending setup access failed.
 */
oserr_t
GraphicsBufferBeginCpu(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* session,
    _In_    const struct GraphicsObjectRef*  buffer,
    _In_    uint64_t                         offset,
    _In_    size_t                           length,
    _In_    enum GraphicsCpuMode             mode,
    _Out_   struct GraphicsCpuView*          viewOut);

/**
 * @brief End a local CPU interval before another job may access the buffer.
 * @param service Serialized core with the backend still alive.
 * @param caller Same authenticated caller that began the interval.
 * @param session Original session, including a closing session.
 * @param access Typed token from Begin; resolves even after public buffer release.
 * @param result Result of the CPU operation. Failed writes invalidate contents.
 *               Retry with exactly the same result after an End failure.
 * @return OS_EOK once access ends, lookup error, changed-result EPROTOCOL, or
 *         retryable backend/libos cleanup error. Matching repeated End succeeds
 *         until the buffer slot or CPU interval is reused. The view must remain
 *         unused after the first attempt; Collect may finish cleanup without it.
 */
oserr_t
GraphicsBufferEndCpu(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* session,
    _In_    const struct GraphicsObjectRef*  access,
    _In_    oserr_t                          result);

#endif
