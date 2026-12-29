/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include <ddk/graphics/cpu_access.h>
#include <string.h>

oserr_t
GraphicsBufferRead(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* session,
    _In_    const struct GraphicsObjectRef*  buffer,
    _In_    uint64_t                         offset,
    _Out_   void*                            bytesOut,
    _In_    size_t                           length)
{
    struct GraphicsCpuView view;
    oserr_t status;

    status = GraphicsBufferBeginCpu(
        service, caller, session, buffer, offset, length, GraphicsCpuRead, &view
    );
    if (status != OS_EOK) {
        return status;
    }
    memcpy(bytesOut, view.Address, length);
    // Bytes may already be copied when ending kernel access fails. The protocol
    // adapter must send an empty error reply, while collection retries only End.
    return GraphicsBufferEndCpu(service, caller, session, &view.Access, OS_EOK);
}

oserr_t
GraphicsBufferWrite(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* session,
    _In_    const struct GraphicsObjectRef*  buffer,
    _In_    uint64_t                         offset,
    _In_    const void*                      bytes,
    _In_    size_t                           length)
{
    struct GraphicsBufferInfo info;
    struct GraphicsCpuView view;
    enum GraphicsCpuMode mode;
    oserr_t status;

    status = GraphicsBufferQuery(service, caller, session, buffer, &info);
    if (status != OS_EOK) {
        return status;
    }
    mode = offset == 0 && length == info.Size ? GraphicsCpuOverwrite : GraphicsCpuWrite;
    status = GraphicsBufferBeginCpu(service, caller, session, buffer, offset, length, mode, &view);
    if (status != OS_EOK) {
        return status;
    }
    memcpy(view.Address, bytes, length);
    return GraphicsBufferEndCpu(service, caller, session, &view.Access, OS_EOK);
}
