/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "private.h"
#include <ddk/graphics/mapping.h>

static void
__MappingReference(
    _In_    const struct GraphicsMappingSlot* mapping,
    _In_    uint32_t                          index,
    _Out_   struct GraphicsObjectRef*         reference)
{
    reference->Slot = index + 1;
    reference->Generation = mapping->Generation;
    reference->Type = GraphicsObjectMapping;
}

static void
__MappingInfo(
    _In_    const struct GraphicsMappingSlot* mapping,
    _Out_   struct GraphicsMappingInfo*       infoOut)
{
    infoOut->Address = mapping->Address;
    infoOut->Length = mapping->Length;
    infoOut->Buffer = mapping->BufferRef;
}

uint32_t
GraphicsMappingSessionUses(
    _In_    const struct GraphicsSessionSlot* session,
    _In_    const struct GraphicsMappingSlot* mapping)
{
    const struct GraphicsSessionResources* resources = &session->Resources;
    uint64_t                               newest;
    uint64_t                               oldest;

    // The session jobs that use the mapping have serial numbers above
    // SessionJobsAtBind and at or below newest. Those at or below
    // SessionJobsEnded have ended, and those above it are still pending.
    newest = mapping->SessionJobsAtRelease;
    if (mapping->State == GraphicsMappingActive) {
        newest = resources->SessionJobsAccepted;
    }
    oldest = mapping->SessionJobsAtBind;
    if (resources->SessionJobsEnded > oldest) {
        oldest = resources->SessionJobsEnded;
    }
    if (newest <= oldest) {
        return 0;
    }

    // At most MaxJobs session jobs are pending, so the count fits.
    return (uint32_t)(newest - oldest);
}

uint32_t
GraphicsBufferSessionUses(
    _In_    const struct GraphicsSessionSlot* session,
    _In_    const struct GraphicsBufferSlot*  buffer)
{
    if (buffer->Mapping == NULL) {
        return 0;
    }
    return GraphicsMappingSessionUses(session, buffer->Mapping);
}

oserr_t
GraphicsFindMapping(
    _In_    struct GraphicsService*         service,
    _In_    struct GraphicsSessionSlot*     session,
    _In_    const struct GraphicsObjectRef* reference,
    _Out_   struct GraphicsMappingSlot**    mappingOut)
{
    struct GraphicsMappingSlot* mapping;

    // Without memory callbacks the session has no mapping table at all.
    if (service->Backend.Memory == NULL) {
        return OS_ENOTSUPPORTED;
    }
    if (reference->Type != GraphicsObjectMapping || !reference->Slot ||
        reference->Slot > __GraphicsMappingCapacity(service)) {
        return OS_ENOENT;
    }
    mapping = &session->Resources.Mappings[reference->Slot - 1];
    if (mapping->State != GraphicsMappingActive || reference->Generation != mapping->Generation) {
        return OS_ENOENT;
    }
    *mappingOut = mapping;
    return OS_EOK;
}

/**
 * @brief Find the mapping created with a creation ID, including a released one
 *        that still waits for Unbind.
 * @return The table index, or the mapping capacity when no mapping has that ID.
 */
static uint32_t
__FindCreation(
    _In_    struct GraphicsService*     service,
    _In_    struct GraphicsSessionSlot* session,
    _In_    uint64_t                    creationId)
{
    struct GraphicsMappingSlot* mapping;
    uint32_t                    i;

    for (i = 0; i < __GraphicsMappingCapacity(service); i++) {
        mapping = &session->Resources.Mappings[i];
        if (mapping->State != GraphicsMappingFree && mapping->CreationId == creationId) {
            return i;
        }
    }
    return __GraphicsMappingCapacity(service);
}

/**
 * @brief Find an unused mapping table entry.
 * @return The table index, or the mapping capacity when the table is full.
 */
static uint32_t
__FindFreeSlot(
    _In_    struct GraphicsService*     service,
    _In_    struct GraphicsSessionSlot* session)
{
    uint32_t i;

    for (i = 0; i < __GraphicsMappingCapacity(service); i++) {
        if (session->Resources.Mappings[i].State == GraphicsMappingFree) {
            return i;
        }
    }
    return __GraphicsMappingCapacity(service);
}

/**
 * @brief Answer a create request whose creation ID is already recorded.
 * @return OS_EOK with the original reference and information for an identical
 *         retry of a live mapping, OS_EPROTOCOL for a retry with another buffer,
 *         or OS_ENOENT for a released mapping.
 */
static oserr_t
__ReplayCreate(
    _In_    const struct GraphicsMappingSlot* mapping,
    _In_    uint32_t                          index,
    _In_    const struct GraphicsObjectRef*   bufferRef,
    _Out_   struct GraphicsObjectRef*         mappingOut,
    _Out_   struct GraphicsMappingInfo*       infoOut)
{
    // Compare with the stored reference instead of looking the buffer up again.
    // The retry must still succeed if the buffer was released in between.
    if (!GraphicsObjectRefEqual(&mapping->BufferRef, bufferRef)) {
        return OS_EPROTOCOL;
    }
    if (mapping->State != GraphicsMappingActive) {
        return OS_ENOENT;
    }
    __MappingReference(mapping, index, mappingOut);
    __MappingInfo(mapping, infoOut);
    return OS_EOK;
}

/**
 * @brief Ask the backend to bind a buffer, and fill in a free table entry.
 * @return OS_EOK, or the Bind error with the entry and the buffer unchanged.
 */
static oserr_t
__BindBuffer(
    _InOut_ struct GraphicsService*         service,
    _In_    struct GraphicsSessionSlot*     session,
    _InOut_ struct GraphicsMappingSlot*     mapping,
    _InOut_ struct GraphicsBufferSlot*      buffer,
    _In_    const struct GraphicsObjectRef* bufferRef,
    _In_    uint64_t                        creationId)
{
    uint64_t address = 0;
    void*    backendMapping = NULL;
    oserr_t  status;

    status = service->Backend.Memory->Bind(
        service->Backend.Device,
        buffer->Storage,
        buffer->Size,
        &address,
        &backendMapping
    );
    if (status != OS_EOK) {
        return status;
    }

    // The mapping counts as a user of the buffer from here on. Collection does
    // not destroy the storage until this mapping has been unbound.
    mapping->Buffer = buffer;
    mapping->BufferRef = *bufferRef;
    mapping->CreationId = creationId;
    mapping->Address = address;
    mapping->Length = buffer->Size;
    mapping->BackendMapping = backendMapping;
    mapping->PendingJobs = 0;
    // Session jobs accepted from now on use this mapping, earlier ones do not.
    mapping->SessionJobsAtBind = session->Resources.SessionJobsAccepted;
    mapping->SessionJobsAtRelease = 0;
    mapping->Generation = service->NextObjectGeneration++;
    mapping->State = GraphicsMappingActive;
    buffer->BoundMappings++;
    buffer->Mapping = mapping;
    return OS_EOK;
}

oserr_t
GraphicsMappingCreate(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* sessionRef,
    _In_    uint64_t                         creationId,
    _In_    const struct GraphicsObjectRef*  bufferRef,
    _Out_   struct GraphicsObjectRef*        mappingOut,
    _Out_   struct GraphicsMappingInfo*      infoOut)
{
    uint32_t                    capacity = __GraphicsMappingCapacity(service);
    struct GraphicsSessionSlot* session;
    struct GraphicsBufferSlot*  buffer;
    struct GraphicsMappingSlot* mapping;
    uint32_t                    index;
    oserr_t                     status;

    status = GraphicsFindSession(service, caller, sessionRef, &session);
    if (status != OS_EOK) {
        return status;
    }
    if (service->Backend.Memory == NULL) {
        return OS_ENOTSUPPORTED;
    }
    if (session->State != GraphicsSlotActive || service->Stopping) {
        return OS_EBUSY;
    }
    if (!creationId) {
        return OS_EINVALPARAMS;
    }

    // Look for an earlier result before checking the buffer or the limits.
    // An identical retry must succeed even when the table is full. Every
    // mapping that is not free was created with an ID at or below the last
    // one, and a session slot is opened again only after all its mappings
    // were unbound. So only such an ID can be a retry, and a new mapping does
    // not search the whole table for it.
    if (creationId <= session->Resources.LastMappingCreationId) {
        index = __FindCreation(service, session, creationId);
        if (index == capacity) {
            return OS_ENOENT;
        }
        return __ReplayCreate(
            &session->Resources.Mappings[index],
            index,
            bufferRef,
            mappingOut,
            infoOut
        );
    }
    status = GraphicsFindBuffer(service, session, bufferRef, &buffer);
    if (status != OS_EOK) {
        return status;
    }

    // One mapping per buffer for now. A released mapping that still waits for
    // Unbind counts too, because its address is still bound to this storage.
    // The buffer's Mapping pointer relies on this rule.
    if (buffer->BoundMappings != 0) {
        return OS_EBUSY;
    }
    index = __FindFreeSlot(service, session);
    if (index == capacity) {
        return OS_EBUSY;
    }
    if (!service->NextObjectGeneration) {
        return OS_EOVERFLOW;
    }

    mapping = &session->Resources.Mappings[index];
    status = __BindBuffer(service, session, mapping, buffer, bufferRef, creationId);
    if (status != OS_EOK) {
        return status;
    }
    session->Resources.LastMappingCreationId = creationId;
    __MappingReference(mapping, index, mappingOut);
    __MappingInfo(mapping, infoOut);
    return OS_EOK;
}

oserr_t
GraphicsMappingQuery(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* sessionRef,
    _In_    const struct GraphicsObjectRef*  mappingRef,
    _Out_   struct GraphicsMappingInfo*      infoOut)
{
    struct GraphicsSessionSlot* session;
    struct GraphicsMappingSlot* mapping;
    oserr_t                     status;

    status = GraphicsFindSession(service, caller, sessionRef, &session);
    if (status != OS_EOK) {
        return status;
    }
    status = GraphicsFindMapping(service, session, mappingRef, &mapping);
    if (status != OS_EOK) {
        return status;
    }
    __MappingInfo(mapping, infoOut);
    return OS_EOK;
}

/**
 * @brief Remove the public reference of an Active mapping. The mapping stays
 *        bound until GraphicsCollectMappings unbinds it.
 * Session jobs accepted from now on no longer use the mapping. Record the
 * newest one that does, so GraphicsMappingSessionUses can count them.
 */
static void
__EndReference(
    _In_    const struct GraphicsSessionSlot* session,
    _InOut_ struct GraphicsMappingSlot*       mapping)
{
    mapping->SessionJobsAtRelease = session->Resources.SessionJobsAccepted;
    mapping->State = GraphicsMappingUnbinding;
}

oserr_t
GraphicsMappingRelease(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* sessionRef,
    _In_    const struct GraphicsObjectRef*  mappingRef)
{
    struct GraphicsSessionSlot* session;
    struct GraphicsMappingSlot* mapping;
    oserr_t                     status;

    status = GraphicsFindSession(service, caller, sessionRef, &session);
    if (status != OS_EOK) {
        return status;
    }
    status = GraphicsFindMapping(service, session, mappingRef, &mapping);
    if (status != OS_EOK) {
        return status;
    }

    // The release is complete once the public reference is gone. A failed
    // Unbind keeps the mapping recorded, and GraphicsServiceCollect retries it.
    __EndReference(session, mapping);
    (void)GraphicsCollectResources(service, session);
    return OS_EOK;
}

/**
 * @brief Unbind one released mapping and drop its use of the buffer.
 * @return OS_EOK when there was nothing to do or Unbind succeeded. Otherwise the
 *         Unbind error, with the mapping still bound and recorded for a retry.
 */
static oserr_t
__UnbindMapping(
    _InOut_ struct GraphicsService*           service,
    _In_    const struct GraphicsSessionSlot* session,
    _InOut_ struct GraphicsMappingSlot*       mapping)
{
    oserr_t status;

    if (mapping->State != GraphicsMappingUnbinding) {
        return OS_EOK;
    }
    // An accepted job may still make the GPU read or write through this
    // address: a list job that names it, or a session job accepted while it
    // was Active. The mapping stays bound until those jobs have finished.
    if (mapping->PendingJobs != 0 || GraphicsMappingSessionUses(session, mapping) != 0) {
        return OS_EOK;
    }
    status = service->Backend.Memory->Unbind(
        service->Backend.Device,
        mapping->Buffer->Storage,
        mapping->BackendMapping
    );
    if (status != OS_EOK) {
        return status;
    }

    // Keep the generation in the free entry. A later mapping in this entry gets
    // a new generation, so the old reference can never name it.
    mapping->Buffer->BoundMappings--;
    mapping->Buffer->Mapping = NULL;
    mapping->Buffer = NULL;
    mapping->BackendMapping = NULL;
    mapping->State = GraphicsMappingFree;
    return OS_EOK;
}

oserr_t
GraphicsCollectMappings(
    _InOut_ struct GraphicsService*     service,
    _InOut_ struct GraphicsSessionSlot* session)
{
    oserr_t  firstError = OS_EOK;
    oserr_t  status;
    uint32_t i;

    if (service->Backend.Memory == NULL) {
        return OS_EOK;
    }
    for (i = 0; i < __GraphicsMappingCapacity(service); i++) {
        status = __UnbindMapping(service, session, &session->Resources.Mappings[i]);
        if (firstError == OS_EOK && status != OS_EOK) {
            firstError = status;
        }
    }
    return firstError;
}

void
GraphicsCloseMappings(
    _InOut_ struct GraphicsService*     service,
    _InOut_ struct GraphicsSessionSlot* session)
{
    struct GraphicsMappingSlot* mapping;
    uint32_t                    i;

    if (service->Backend.Memory == NULL) {
        return;
    }
    for (i = 0; i < __GraphicsMappingCapacity(service); i++) {
        mapping = &session->Resources.Mappings[i];
        if (mapping->State == GraphicsMappingActive) {
            __EndReference(session, mapping);
        }
    }
}
