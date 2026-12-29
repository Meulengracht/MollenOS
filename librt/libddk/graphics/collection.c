/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "private.h"
#include <string.h>

static oserr_t
__CollectBuffer(
    _InOut_ struct GraphicsService*     service,
    _InOut_ struct GraphicsSessionSlot* session,
    _InOut_ struct GraphicsBufferSlot*  buffer)
{
    oserr_t status;

    if (buffer->Storage == NULL) {
        return OS_EOK;
    }
    if (buffer->Cpu.State == GraphicsCpuActive) {
        // Disconnect is not proof that a local task stopped using its view.
        // Only its explicit End permits collection to touch or release storage.
        return buffer->Public ? OS_EOK : OS_EBUSY;
    }
    status = GraphicsFinishCpuAccess(service, session, buffer);
    if (status != OS_EOK) {
        return status;
    }
    status = OSBufferReservationReclaim(&service->Resources.Pool, 1, &buffer->Reservation);
    if (status != OS_EOK) {
        return status;
    }
    // A bound mapping still lets the GPU reach this storage. The storage can be
    // destroyed only after the last mapping has been unbound.
    if (buffer->Public || buffer->PendingJobs != 0 || buffer->BoundMappings != 0) {
        return OS_EOK;
    }
    // A client view token that is not revoked still lets the client attach this
    // storage. Destroying the storage first would leave such a token working.
    if (buffer->ClientView.State != GraphicsClientViewNone) {
        return OS_EOK;
    }
    status = service->Backend.Storage->Destroy(service->Backend.Device, buffer->Storage);
    if (status != OS_EOK) {
        return status;
    }
    session->Resources.Bytes -= buffer->Size;
    buffer->Storage = NULL;
    buffer->Size = 0;

    // The token of an imported buffer is not needed once its storage is gone,
    // and its secret should not stay in memory.
    buffer->Origin = GraphicsBufferCreated;
    memset(&buffer->Import, 0, sizeof(buffer->Import));
    return OS_EOK;
}

oserr_t
GraphicsCollectResources(
    _InOut_ struct GraphicsService*     service,
    _InOut_ struct GraphicsSessionSlot* session)
{
    struct GraphicsJobSlot* job;
    oserr_t firstError = OS_EOK;
    oserr_t status;
    uint32_t i;

    for (i = 0; i < service->Info.Resources.MaxJobs; i++) {
        job = &session->Resources.Jobs[i];
        if (job->State != GraphicsJobComplete || job->Public) {
            continue;
        }
        status = OSFencePoolRelease(&service->Resources.Pool, &job->Completion);
        if (status == OS_EOK) {
            job->State = GraphicsJobFree;
        } else if (firstError == OS_EOK) {
            firstError = status;
        }
    }

    // The session reservation keeps the completion of the newest session job
    // until it is reclaimed. Reclaim it after freeing job entries, so no fence
    // of a freed entry stays alive. The fence pool size in resources.c relies
    // on this.
    if (service->Backend.Storage != NULL) {
        status = OSBufferReservationReclaim(&service->Resources.Pool, 1, &session->Resources.SessionReservation);
        if (firstError == OS_EOK && status != OS_EOK) {
            firstError = status;
        }
    }

    // Unbind mappings and revoke client view tokens before buffers, so a buffer whose
    // last mapping is unbound or whose token is revoked here can have its
    // storage destroyed in the same pass.
    status = GraphicsCollectMappings(service, session);
    if (firstError == OS_EOK && status != OS_EOK) {
        firstError = status;
    }
    status = GraphicsCollectClientViews(service, session);
    if (firstError == OS_EOK && status != OS_EOK) {
        firstError = status;
    }
    for (i = 0; i < service->Info.Resources.MaxBuffers; i++) {
        status = __CollectBuffer(service, session, &session->Resources.Buffers[i]);
        if (firstError == OS_EOK && status != OS_EOK) {
            firstError = status;
        }
    }
    return firstError;
}

oserr_t
GraphicsCloseResources(
    _InOut_ struct GraphicsService*     service,
    _InOut_ struct GraphicsSessionSlot* session)
{
    oserr_t status;
    uint32_t i;

    for (i = 0; i < service->Info.Resources.MaxJobs; i++) {
        session->Resources.Jobs[i].Public = false;
    }
    for (i = 0; i < service->Info.Resources.MaxBuffers; i++) {
        session->Resources.Buffers[i].Public = false;
    }
    GraphicsCloseMappings(service, session);
    // Every public reference is gone, so the session's pending waits end now
    // with OS_ENOENT. A wait never keeps a session open.
    GraphicsCheckWaits(service, session);
    status = GraphicsCollectResources(service, session);
    if (status != OS_EOK) {
        return status;
    }
    for (i = 0; i < service->Info.Resources.MaxJobs; i++) {
        if (session->Resources.Jobs[i].State != GraphicsJobFree) {
            return OS_EBUSY;
        }
    }
    // A buffer stays charged while a job or a bound mapping still uses it.
    if (session->Resources.Bytes != 0) {
        return OS_EBUSY;
    }

    // Every job has ended, so the progress record can show its final state.
    // The tokens this session got as a reader go too, so its slot is freed
    // only once no token of it works any more.
    return GraphicsCloseProgress(service, session);
}
