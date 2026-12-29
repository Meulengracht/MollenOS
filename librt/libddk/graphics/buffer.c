/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "private.h"
#include <os/syslog.h>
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
 * @brief Find the slot of the buffer that a creation ID made. Created and
 *        imported buffers share one sequence of creation IDs, and the buffer
 *        may sit in any slot, so every slot is searched.
 * @return The slot index, or MaxBuffers when no slot with storage has the ID.
 */
static uint32_t
__FindCreation(
    _In_    struct GraphicsService*     service,
    _In_    struct GraphicsSessionSlot* session,
    _In_    uint64_t                    creationId)
{
    struct GraphicsBufferSlot* buffer;
    uint32_t                   i;

    for (i = 0; i < service->Info.Resources.MaxBuffers; i++) {
        buffer = &session->Resources.Buffers[i];
        if (buffer->Storage != NULL && buffer->CreationId == creationId) {
            return i;
        }
    }
    return service->Info.Resources.MaxBuffers;
}

/**
 * @brief Answer a create request whose creation ID is not above the last one
 *        the session used. Such an ID can only be a retry.
 * @return OS_EOK with the original reference for an identical retry of a live
 *         buffer, OS_EPROTOCOL for a retry with another size or with the ID of
 *         an imported buffer, or OS_ENOENT for a released buffer or an ID
 *         that made no buffer.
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
    uint32_t                   index;

    index = __FindCreation(service, session, creationId);
    if (index == service->Info.Resources.MaxBuffers) {
        return OS_ENOENT;
    }
    buffer = &session->Resources.Buffers[index];
    if (buffer->Origin != GraphicsBufferCreated || buffer->Size != size) {
        return OS_EPROTOCOL;
    }
    if (!buffer->Public) {
        return OS_ENOENT;
    }
    __BufferReference(buffer, index, bufferOut);
    return OS_EOK;
}

/**
 * @brief Tell whether a token is the one an imported buffer was attached
 *        from. The export ID names the kernel record, and the secret proves
 *        that the token is the one the exporter handed out.
 */
static bool
__SameImportToken(
    _In_    const struct GraphicsBufferImport* import,
    _In_    const GrantToken_t*                token)
{
    return import->ExportGlobalHandleID == token->ExportGlobalHandleID &&
        memcmp(import->Secret, token->Secret, sizeof(import->Secret)) == 0;
}

/**
 * @brief Answer an import request whose creation ID is not above the last
 *        one the session used. Such an ID can only be a retry. A retry
 *        attaches nothing, so it also works after the exporter revoked the
 *        token.
 * @return OS_EOK with the original reference and size for a retry of a live
 *         import with the same token, OS_EPROTOCOL for a retry with another
 *         token or with the ID of a created buffer, or OS_ENOENT for a
 *         released buffer or an ID that made no buffer.
 */
static oserr_t
__ReplayImport(
    _In_    struct GraphicsService*     service,
    _In_    struct GraphicsSessionSlot* session,
    _In_    uint64_t                    creationId,
    _In_    const GrantToken_t*         token,
    _Out_   struct GraphicsObjectRef*   bufferOut,
    _Out_   uint64_t*                   sizeOut)
{
    struct GraphicsBufferSlot* buffer;
    uint32_t                   index;

    index = __FindCreation(service, session, creationId);
    if (index == service->Info.Resources.MaxBuffers) {
        return OS_ENOENT;
    }
    buffer = &session->Resources.Buffers[index];
    if (buffer->Origin != GraphicsBufferImported || !__SameImportToken(&buffer->Import, token)) {
        return OS_EPROTOCOL;
    }
    if (!buffer->Public) {
        return OS_ENOENT;
    }
    __BufferReference(buffer, index, bufferOut);
    *sizeOut = buffer->Size;
    return OS_EOK;
}

oserr_t
GraphicsFindImport(
    _In_    struct GraphicsService*      service,
    _In_    uuid_t                       exportId,
    _Out_   struct GraphicsSessionSlot** sessionOut,
    _Out_   struct GraphicsBufferSlot**  bufferOut)
{
    struct GraphicsSessionSlot* session;
    struct GraphicsBufferSlot*  buffer;
    uint32_t                    i;
    uint32_t                    j;

    // A free session slot has no storage left, because a session closes only
    // after all its storage was destroyed. So every slot can be searched.
    for (i = 0; i < service->Info.MaxSessions; i++) {
        session = &service->Sessions[i];
        for (j = 0; j < service->Info.Resources.MaxBuffers; j++) {
            buffer = &session->Resources.Buffers[j];
            if (buffer->Storage == NULL || buffer->Origin != GraphicsBufferImported) {
                continue;
            }
            if (buffer->Import.ExportGlobalHandleID == exportId) {
                *sessionOut = session;
                *bufferOut = buffer;
                return OS_EOK;
            }
        }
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

/**
 * @brief Make a free buffer slot ready for new storage.
 * Reinitialization clears a previous allocation's failed-writer history.
 * The slot becomes free only after all old jobs and reservation refs ended.
 * The reader capacity that setup chose for every reservation is kept.
 * @return OS_EOK, or the error of OSBufferReservationInitialize.
 */
static oserr_t
__PrepareSlot(
    _InOut_ struct GraphicsBufferSlot* buffer)
{
    OSBufferIdentity_t identity = buffer->Reservation.Identity;
    unsigned int       readers = buffer->Reservation.ReaderCapacity;
    oserr_t            status;

    status = OSBufferReservationInitialize(
        buffer->ReservationStorage,
        OSBufferReservationSize(readers),
        &identity,
        readers
    );
    if (status != OS_EOK) {
        // The slot is free and its reservation was set up at service start,
        // so this points at a fault in the core, not at the request.
        ERROR("graphics: resetting the reservation of a free buffer slot failed: %u", status);
    }
    return status;
}

/**
 * @brief Record new storage in a prepared slot and make the buffer public.
 * Nothing in here can fail, so the caller has already got the storage.
 * A recycled buffer must not accept an End token from its old allocation.
 * Its client view needs no reset here: storage is destroyed only after a
 * successful revoke, and that revoke already cleared the record. Storage is
 * also destroyed only after its CPU interval became Idle, so clearing the
 * interval leaves the session's CpuIntervals count as it is.
 */
static void
__PublishBuffer(
    _InOut_ struct GraphicsService*     service,
    _InOut_ struct GraphicsSessionSlot* session,
    _In_    uint32_t                    index,
    _In_    void*                       storage,
    _In_    uint64_t                    size,
    _In_    uint64_t                    creationId,
    _In_    enum GraphicsBufferOrigin   origin,
    _Out_   struct GraphicsObjectRef*   bufferOut)
{
    struct GraphicsBufferSlot* buffer = &session->Resources.Buffers[index];

    memset(&buffer->Cpu, 0, sizeof(buffer->Cpu));
    buffer->Storage = storage;
    buffer->Origin = origin;
    buffer->Size = size;
    buffer->CreationId = creationId;
    buffer->Generation = service->NextObjectGeneration++;
    buffer->Public = true;
    session->Resources.Bytes += size;
    session->Resources.LastBufferCreationId = creationId;
    __BufferReference(buffer, index, bufferOut);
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
    uint32_t freeIndex;
    void* storage = NULL;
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
    status = __PrepareSlot(&session->Resources.Buffers[freeIndex]);
    if (status != OS_EOK) {
        return status;
    }
    status = service->Backend.Storage->Create(service->Backend.Device, size, &storage);
    if (status != OS_EOK) {
        return status;
    }
    __PublishBuffer(service, session, freeIndex, storage, size, creationId, GraphicsBufferCreated, bufferOut);
    return OS_EOK;
}

oserr_t
GraphicsBufferImport(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* reference,
    _In_    uint64_t                         creationId,
    _In_    const GrantToken_t*              token,
    _Out_   struct GraphicsObjectRef*        bufferOut,
    _Out_   uint64_t*                        sizeOut)
{
    const struct GraphicsResourceLimits* limits = &service->Info.Resources;
    struct GraphicsSessionSlot* session;
    struct GraphicsSessionSlot* owner;
    struct GraphicsBufferSlot*  buffer;
    uint32_t                    freeIndex;
    uint64_t                    length;
    void*                       storage = NULL;
    oserr_t                     status;

    status = GraphicsFindSession(service, caller, reference, &session);
    if (status != OS_EOK) {
        return status;
    }
    if (service->Backend.Storage == NULL || service->Backend.Storage->Import == NULL) {
        return OS_ENOTSUPPORTED;
    }
    if (session->State != GraphicsSlotActive || service->Stopping) {
        return OS_EBUSY;
    }
    if (!creationId) {
        return OS_EINVALPARAMS;
    }

    // Imports share the creation IDs of create_buffer, so the rule of
    // GraphicsBufferCreate holds: an ID at or below the last one can only be
    // a retry. A retry is answered before the token is looked at further.
    if (creationId <= session->Resources.LastBufferCreationId) {
        return __ReplayImport(service, session, creationId, token, bufferOut, sizeOut);
    }

    // The length comes from the token, which the kernel checks again when the
    // storage attaches it. Checking it here first keeps a token that is too
    // large from reaching the kernel at all.
    length = token->Options.Data.SHM.Length;
    if (token->Options.ResourceType != GrantTokenResourceTypeSHM || !length || length > limits->MaxBufferBytes) {
        return OS_EINVALPARAMS;
    }

    // A token has one live import in the whole service, so a display image
    // has one importing session, and open_progress one answer. The same
    // export ID counts as the same token. A repeat of this request was
    // answered above. The token can be imported again once the storage of
    // the first import is gone.
    if (GraphicsFindImport(service, token->ExportGlobalHandleID, &owner, &buffer) == OS_EOK) {
        return OS_EBUSY;
    }

    // The imported bytes count against the session like its own buffers. The
    // service makes no storage for them, but a mapping of them takes GPU
    // addresses, which the session limit shares out between sessions.
    freeIndex = __FindFreeSlot(service, session);
    if (freeIndex == limits->MaxBuffers || length > limits->MaxSessionBytes - session->Resources.Bytes) {
        return OS_EBUSY;
    }
    if (!service->NextObjectGeneration) {
        return OS_EOVERFLOW;
    }
    buffer = &session->Resources.Buffers[freeIndex];
    status = __PrepareSlot(buffer);
    if (status != OS_EOK) {
        return status;
    }

    // The progress record exists from the first import on, so a reader can
    // find it as soon as the buffer is public. When the attach below fails,
    // the record stays for the life of the session.
    status = GraphicsProgressRecordMake(service, session);
    if (status != OS_EOK) {
        return status;
    }
    status = service->Backend.Storage->Import(service->Backend.Device, token, &storage);
    if (status != OS_EOK) {
        return status;
    }

    // The token is kept for retries, for the rule of one live import per
    // token, and for open_progress. Nothing below can fail.
    buffer->Import.ExportGlobalHandleID = token->ExportGlobalHandleID;
    memcpy(buffer->Import.Secret, token->Secret, sizeof(buffer->Import.Secret));
    __PublishBuffer(service, session, freeIndex, storage, length, creationId, GraphicsBufferImported, bufferOut);
    *sizeOut = length;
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
