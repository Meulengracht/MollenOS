/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "private.h"
#include <ddk/graphics/cpu_access.h>

void
GraphicsSetCpuState(
    _InOut_ struct GraphicsSessionSlot* session,
    _InOut_ struct GraphicsBufferSlot*  buffer,
    _In_    enum GraphicsCpuState       state)
{
    bool wasOpen = buffer->Cpu.State != GraphicsCpuIdle;
    bool isOpen = state != GraphicsCpuIdle;

    if (!wasOpen && isOpen) {
        session->Resources.CpuIntervals++;
    } else if (wasOpen && !isOpen) {
        session->Resources.CpuIntervals--;
    }
    buffer->Cpu.State = state;
}

oserr_t
GraphicsFinishCpuAccess(
    _InOut_ struct GraphicsService*     service,
    _InOut_ struct GraphicsSessionSlot* session,
    _InOut_ struct GraphicsBufferSlot*  buffer)
{
    struct GraphicsCpuInterval* cpu = &buffer->Cpu;
    oserr_t status;

    if (cpu->State == GraphicsCpuIdle) {
        return OS_EOK;
    }
    if (cpu->State != GraphicsCpuEnding) {
        return OS_EBUSY;
    }
    if (cpu->BackendActive) {
        status = service->Backend.Storage->EndCpu(service->Backend.Device, buffer->Storage);
        if (status != OS_EOK) {
            // A failed kernel/cache handoff is not a completed CPU interval.
            // Keep the reservation and backing storage until retry succeeds.
            return status;
        }
        cpu->BackendActive = false;
        cpu->Address = NULL;
    }
    if (cpu->Access.Job.Completion.Generation != 0) {
        status = OSBufferAccessFinish(&cpu->Access.Job, cpu->Result);
        if (status != OS_EOK) {
            return status;
        }
    }
    GraphicsSetCpuState(session, buffer, GraphicsCpuIdle);
    return OS_EOK;
}

static oserr_t
__BeginInterval(
    _InOut_ struct GraphicsService*     service,
    _InOut_ struct GraphicsSessionSlot* session,
    _InOut_ struct GraphicsBufferSlot*  buffer,
    _In_    uint64_t                   offset,
    _In_    size_t                     length,
    _In_    enum GraphicsCpuMode       mode)
{
    struct GraphicsCpuInterval* cpu = &buffer->Cpu;
    OSFenceReference_t producer = { 0 };
    enum OSBufferAccessMode reservationMode;
    oserr_t status;
    oserr_t result;

    reservationMode = mode == GraphicsCpuRead ? OSBufferAccessRead : OSBufferAccessWrite;
    if (mode == GraphicsCpuOverwrite) {
        reservationMode = OSBufferAccessOverwrite;
    }
    status = OSFencePoolTryTake(&service->Resources.Pool, &producer);
    if (status != OS_EOK) {
        return status;
    }
    // Reserve capacity before beginning kernel access. A kernel conflict then
    // returns without publishing a failed writer or changing valid contents.
    status = service->Backend.Storage->BeginCpu(
        service->Backend.Device, buffer->Storage, offset, length, mode, &cpu->Address
    );
    if (status != OS_EOK) {
        (void)OSFencePoolRelease(&service->Resources.Pool, &producer);
        return status;
    }
    cpu->BackendActive = true;
    cpu->Generation = 0;
    GraphicsSetCpuState(session, buffer, GraphicsCpuEnding);
    status = GraphicsPublishAccess(service, buffer, reservationMode, &producer, &cpu->Access);
    if (status == OS_EOK) {
        status = OSBufferAccessPoll(&cpu->Access.Job, &result);
        if (status == OS_EOK) {
            status = result;
        }
    }
    if (status != OS_EOK) {
        // No view escaped. Setup can end its backend access, but a failed End
        // still needs the ordinary cleanup path and must block new submissions.
        cpu->Result = status;
        (void)OSFencePoolRelease(&service->Resources.Pool, &producer);
        (void)GraphicsFinishCpuAccess(service, session, buffer);
        return status;
    }
    GraphicsSetCpuState(session, buffer, GraphicsCpuActive);
    cpu->Generation = service->NextObjectGeneration++;
    return OS_EOK;
}

oserr_t
GraphicsBufferBeginCpu(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* sessionRef,
    _In_    const struct GraphicsObjectRef*  bufferRef,
    _In_    uint64_t                         offset,
    _In_    size_t                           length,
    _In_    enum GraphicsCpuMode             mode,
    _Out_   struct GraphicsCpuView*          viewOut)
{
    struct GraphicsSessionSlot* session;
    struct GraphicsBufferSlot* buffer;
    oserr_t status;

    status = GraphicsFindSession(service, caller, sessionRef, &session);
    if (status != OS_EOK) {
        return status;
    }
    if (session->State != GraphicsSlotActive || service->Stopping) {
        return OS_EBUSY;
    }
    status = GraphicsFindBuffer(service, session, bufferRef, &buffer);
    if (status != OS_EOK) {
        return status;
    }
    if (mode < GraphicsCpuRead || mode > GraphicsCpuOverwrite) {
        return OS_EINVALPARAMS;
    }
    if (!GraphicsBufferRangeValid(buffer->Size, offset, length)) {
        return OS_EINVALPARAMS;
    }
    if (mode == GraphicsCpuOverwrite && (offset != 0 || length != buffer->Size)) {
        return OS_EINVALPARAMS;
    }
    // A pending job may still use the bytes: a list job that names the buffer,
    // or a session job accepted while the buffer had a live mapping.
    if (buffer->PendingJobs != 0 || GraphicsBufferSessionUses(session, buffer) != 0) {
        return OS_EBUSY;
    }
    if (buffer->Cpu.State != GraphicsCpuIdle) {
        return OS_EBUSY;
    }
    if (!service->NextObjectGeneration) {
        return OS_EOVERFLOW;
    }
    status = __BeginInterval(service, session, buffer, offset, length, mode);
    if (status != OS_EOK) {
        return status;
    }
    viewOut->Access.Slot = bufferRef->Slot;
    viewOut->Access.Generation = buffer->Cpu.Generation;
    viewOut->Access.Type = GraphicsObjectCpuAccess;
    viewOut->Address = buffer->Cpu.Address;
    viewOut->Length = length;
    return OS_EOK;
}

oserr_t
GraphicsBufferEndCpu(
    _InOut_ struct GraphicsService*          service,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* sessionRef,
    _In_    const struct GraphicsObjectRef*  access,
    _In_    oserr_t                          result)
{
    struct GraphicsSessionSlot* session;
    struct GraphicsBufferSlot* buffer;
    oserr_t status;

    status = GraphicsFindSession(service, caller, sessionRef, &session);
    if (status != OS_EOK) {
        return status;
    }
    if (access->Type != GraphicsObjectCpuAccess || !access->Slot ||
        access->Slot > service->Info.Resources.MaxBuffers) {
        return OS_ENOENT;
    }
    buffer = &session->Resources.Buffers[access->Slot - 1];
    if (!access->Generation || access->Generation != buffer->Cpu.Generation) {
        return OS_ENOENT;
    }
    if (buffer->Cpu.State == GraphicsCpuActive) {
        // From this point the caller may no longer touch the view. Collection
        // is allowed to finish a failed End without calling the original task.
        buffer->Cpu.Result = result;
        GraphicsSetCpuState(session, buffer, GraphicsCpuEnding);
    } else if (buffer->Cpu.Result != result) {
        return OS_EPROTOCOL;
    }
    status = GraphicsFinishCpuAccess(service, session, buffer);
    if (status == OS_EOK) {
        (void)GraphicsCollectResources(service, session);
    }
    return status;
}
