/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "private.h"
#include <string.h>

static void
__BufferReference(
    _In_    const struct GraphicsBufferSlot* buffer,
    _In_    uint32_t                         index,
    _Out_   struct GraphicsObjectRef*        reference)
{
    reference->Slot = index + 1;
    reference->Generation = buffer->Generation;
    reference->Type = GraphicsObjectBuffer;
}

bool
GraphicsBufferRangeValid(
    _In_    uint64_t size,
    _In_    uint64_t offset,
    _In_    uint64_t length)
{
    // Subtract instead of adding offset and length, which could wrap around.
    return length != 0 && offset <= size && length <= size - offset;
}

oserr_t
GraphicsFindBuffer(
    _In_    struct GraphicsService*         service,
    _In_    struct GraphicsSessionSlot*     session,
    _In_    const struct GraphicsObjectRef* reference,
    _Out_   struct GraphicsBufferSlot**     bufferOut)
{
    struct GraphicsBufferSlot* buffer;

    if (reference->Type != GraphicsObjectBuffer || !reference->Slot ||
        reference->Slot > service->Info.Resources.MaxBuffers) {
        return OS_ENOENT;
    }
    buffer = &session->Resources.Buffers[reference->Slot - 1];
    if (!buffer->Public || reference->Generation != buffer->Generation) {
        return OS_ENOENT;
    }
    *bufferOut = buffer;
    return OS_EOK;
}

/**
 * @brief Answer a create request whose creation ID is not above the last one
 *        the session used. Such an ID can only be a retry, and the buffer it
 *        made may sit in any slot, so every slot is searched.
 * @return OS_EOK with the original reference for an identical retry of a live
 *         buffer, OS_EPROTOCOL for a retry with another size, or OS_ENOENT for
 *         a released buffer or an ID that made no buffer.
 */
static oserr_t
__ReplayCreate(
    _In_    struct GraphicsService*     service,
    _In_    struct GraphicsSessionSlot* session,
    _In_    uint64_t                    creationId,
    _In_    uint64_t                    size,
    _Out_   struct GraphicsObjectRef*   bufferOut)
{
    struct GraphicsBufferSlot* buffer;
    uint32_t                   i;

    for (i = 0; i < service->Info.Resources.MaxBuffers; i++) {
        buffer = &session->Resources.Buffers[i];
        if (buffer->Storage == NULL || buffer->CreationId != creationId) {
            continue;
        }
        if (buffer->Size != size) {
            return OS_EPROTOCOL;
        }
        if (!buffer->Public) {
            return OS_ENOENT;
        }
        __BufferReference(buffer, i, bufferOut);
        return OS_EOK;
    }
    return OS_ENOENT;
}

/**
 * @brief Find the first buffer slot without storage.
 * @return The slot index, or MaxBuffers when every slot holds storage.
 */
static uint32_t
__FindFreeSlot(
    _In_    struct GraphicsService*     service,
    _In_    struct GraphicsSessionSlot* session)
{
    uint32_t i;

    for (i = 0; i < service->Info.Resources.MaxBuffers; i++) {
        if (session->Resources.Buffers[i].Storage == NULL) {
            return i;
        }
    }
    return service->Info.Resources.MaxBuffers;
}

oserr_t
GraphicsBufferCreate(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* reference,
    _In_    uint64_t                         creationId,
    _In_    uint64_t                         size,
    _Out_   struct GraphicsObjectRef*        bufferOut)
{
    const struct GraphicsResourceLimits* limits = &service->Info.Resources;
    struct GraphicsSessionSlot* session;
    struct GraphicsBufferSlot* buffer;
    uint32_t freeIndex;
    void* storage = NULL;
    OSBufferIdentity_t identity;
    unsigned int readers;
    oserr_t status;

    status = GraphicsFindSession(service, caller, reference, &session);
    if (status != OS_EOK) {
        return status;
    }
    if (service->Backend.Storage == NULL) {
        return OS_ENOTSUPPORTED;
    }
    if (session->State != GraphicsSlotActive || service->Stopping) {
        return OS_EBUSY;
    }
    if (!creationId) {
        return OS_EINVALPARAMS;
    }

    // Every buffer with storage was created with an ID at or below the last
    // one. A session slot is opened again only after all its storage was
    // destroyed, and the last ID starts at zero then. So a larger ID cannot
    // be a retry, and only the first free slot is needed. This keeps a new
    // buffer from searching the whole table.
    if (creationId <= session->Resources.LastBufferCreationId) {
        return __ReplayCreate(service, session, creationId, size, bufferOut);
    }
    if (!size || size > limits->MaxBufferBytes) {
        return OS_EINVALPARAMS;
    }
    freeIndex = __FindFreeSlot(service, session);
    if (freeIndex == limits->MaxBuffers || size > limits->MaxSessionBytes - session->Resources.Bytes) {
        return OS_EBUSY;
    }
    if (!service->NextObjectGeneration) {
        return OS_EOVERFLOW;
    }
    buffer = &session->Resources.Buffers[freeIndex];

    // Reinitialization clears a previous allocation's failed-writer history.
    // The slot becomes free only after all old jobs and reservation refs ended.
    // Keep the reader capacity that setup chose for every reservation.
    identity = buffer->Reservation.Identity;
    readers = buffer->Reservation.ReaderCapacity;
    status = OSBufferReservationInitialize(
        buffer->ReservationStorage,
        OSBufferReservationSize(readers),
        &identity,
        readers
    );
    if (status != OS_EOK) {
        return status;
    }
    status = service->Backend.Storage->Create(service->Backend.Device, size, &storage);
    if (status != OS_EOK) {
        return status;
    }
    // A recycled buffer must not accept an End token from its old allocation.
    // Its client view needs no reset here: storage is destroyed only after a
    // successful revoke, and that revoke already cleared the record. Storage
    // is also destroyed only after its CPU interval became Idle, so clearing
    // the interval leaves the session's CpuIntervals count as it is.
    memset(&buffer->Cpu, 0, sizeof(buffer->Cpu));
    buffer->Storage = storage;
    buffer->Size = size;
    buffer->CreationId = creationId;
    buffer->Generation = service->NextObjectGeneration++;
    buffer->Public = true;
    session->Resources.Bytes += size;
    session->Resources.LastBufferCreationId = creationId;
    __BufferReference(buffer, freeIndex, bufferOut);
    return OS_EOK;
}

oserr_t
GraphicsBufferQuery(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* sessionRef,
    _In_    const struct GraphicsObjectRef*  bufferRef,
    _Out_   struct GraphicsBufferInfo*       infoOut)
{
    struct GraphicsSessionSlot* session;
    struct GraphicsBufferSlot* buffer;
    oserr_t status;

    status = GraphicsFindSession(service, caller, sessionRef, &session);
    if (status != OS_EOK) {
        return status;
    }
    status = GraphicsFindBuffer(service, session, bufferRef, &buffer);
    if (status == OS_EOK) {
        infoOut->Size = buffer->Size;
        infoOut->PendingUses = buffer->PendingJobs + GraphicsBufferSessionUses(session, buffer) +
            (buffer->Cpu.State != GraphicsCpuIdle ? 1 : 0);
    }
    return status;
}

oserr_t
GraphicsBufferRelease(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* sessionRef,
    _In_    const struct GraphicsObjectRef*  bufferRef)
{
    struct GraphicsSessionSlot* session;
    struct GraphicsBufferSlot* buffer;
    oserr_t status;

    status = GraphicsFindSession(service, caller, sessionRef, &session);
    if (status != OS_EOK) {
        return status;
    }
    status = GraphicsFindBuffer(service, session, bufferRef, &buffer);
    if (status != OS_EOK) {
        return status;
    }
    // Success acknowledges removal of the public reference, not freed storage.
    // Job references and quota charges survive until collection can destroy it.
    buffer->Public = false;
    // Pending waits on this buffer end now with OS_ENOENT. Its jobs go on.
    GraphicsCheckWaits(service, session);
    (void)GraphicsCollectResources(service, session);
    return OS_EOK;
}
