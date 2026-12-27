/**
 * MollenOS
 *
 * Copyright, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 *
 * DMA System Calls
 */

//#define __TRACE

#include <os/types/syscall.h>
#include <capabilities.h>
#include <debug.h>
#include <memoryspace.h>
#include <shm/record.h>
#include <shm/shm.h>
#include <shm/device.h>
#include <string.h>

static oserr_t
__CleanupContext(
    _In_ SHMRecord_t* record)
{
    struct SHMDeviceContext* context = SHMRecordDetachObject(record);

    SHMDeviceContextAbandon(&context);
    SHMRecordAttachObject(record, context);
    return OS_EOK;
}

static oserr_t
__ReleaseContext(
    _In_ SHMRecord_t* record)
{
    struct SHMDeviceContext* context = SHMRecordDetachObject(record);
    oserr_t                  status;

    status = SHMDeviceContextClose(&context);
    SHMRecordAttachObject(record, context);
    return status;
}

static oserr_t
__CleanupMapping(
    _In_ SHMRecord_t* record)
{
    struct SHMDeviceMapping* mapping = SHMRecordDetachObject(record);
    oserr_t                  status;

    status = SHMDeviceAbandon(&mapping);
    SHMRecordAttachObject(record, mapping);
    return status;
}

static oserr_t
__UnmapMapping(
    _In_ SHMRecord_t* record)
{
    SHMDeviceMapping_t*   mapping = SHMRecordGetObject(record);
    SHMDeviceOperation_t* operation = NULL;
    oserr_t               status;

    status = SHMDeviceMappingBeginOperation(record, mapping, SHMDeviceOperationRelease, &operation);
    if (status != OS_EOK) {
        ERROR("__UnmapMapping: SHMDeviceMappingBeginOperation resource %u failed: %u",
              SHMRecordGetHandle(record), status);
        return status;
    }

    SHMRecordDetachObject(record);
    status = SHMDeviceUnmap(operation, &mapping);
    if (status != OS_EOK) {
        ERROR("__UnmapMapping: SHMDeviceUnmap resource %u failed: %u",
              SHMRecordGetHandle(record), status);
    }

    SHMRecordAttachObject(record, mapping);

    // SHMDeviceUnmap can drop the mapping's initial reference, so the operation
    // token keeps the mapping struct alive until SHMDeviceOperationEnd returns.
    SHMDeviceOperationEnd(&operation);
    return status;
}

static oserr_t
__BeginMappingAccess(
    _In_ SHMRecord_t*                           record,
    _In_ const struct SHMAccessBeginParameters* parameters,
    _In_ OSAsyncContext_t*                      async)
{
    SHMDeviceOperation_t* operation = NULL;
    oserr_t               status;

    struct SHMAccessWait wait = {
        .Mode = parameters->Mode,
        .Async = async,
        .Deadline = &parameters->Deadline
    };

    if (parameters->Write) {
        return OS_EINVALPARAMS;
    }

    status = SHMDeviceMappingBeginOperation(
        record,
        SHMRecordGetObject(record),
        SHMDeviceOperationSubmit,
        &operation
    );
    if (status != OS_EOK) {
        return status;
    }

    switch (parameters->Kind) {
        case DMAAccessTransfer:
            status = SHMDeviceSyncForDevice(
                operation,
                SHMRecordGetObject(record),
                parameters->Offset,
                parameters->Length,
                &wait
            );
            if (status == OS_EFORKED) {
                goto exit;
            } else if (status != OS_EOK) {
                ERROR("__BeginMappingAccess: SHMDeviceSyncForDevice resource %u failed: %u",
                      SHMRecordGetHandle(record), status);
                goto exit;
            }
            break;
        case DMAAccessUse:
            if (parameters->Offset != 0 || parameters->Length != 0) {
                status = OS_EINVALPARAMS;
                goto exit;
            }

            status = SHMDeviceBeginUse(operation, SHMRecordGetObject(record), &wait);
            if (status == OS_EFORKED) {
                goto exit;
            } else if (status != OS_EOK) {
                ERROR("__BeginMappingAccess: SHMDeviceBeginUse resource %u failed: %u",
                      SHMRecordGetHandle(record), status);
                goto exit;
            }
            break;
        default:
            status = OS_EINVALPARAMS;
            goto exit;
    }

    status = SHMDeviceOperationCheck(operation);
    if (status != OS_EOK) {
        ERROR("__BeginMappingAccess: SHMDeviceOperationCheck resource %u failed: %u",
              SHMRecordGetHandle(record), status);
    }

exit:
    if (status != OS_EFORKED) {
        SHMDeviceOperationEnd(&operation);
    }
    return status;
}

static oserr_t
__EndMappingAccess(
    _In_ SHMRecord_t*                         record,
    _In_ const struct SHMAccessEndParameters* parameters)
{
    SHMDeviceOperation_t* operation = NULL;
    oserr_t               status;

    status = SHMDeviceMappingBeginOperation(
        record,
        SHMRecordGetObject(record),
        SHMDeviceOperationComplete,
        &operation
    );
    if (status != OS_EOK) {
        return status;
    }

    switch (parameters->Kind) {
        case DMAAccessTransfer:
            status = SHMDeviceSyncForCpu(
                operation,
                SHMRecordGetObject(record),
                parameters->Length
            );
            if (status != OS_EOK) {
                ERROR("__EndMappingAccess: SHMDeviceSyncForCpu resource %u failed: %u",
                      SHMRecordGetHandle(record), status);
            }
            break;
        case DMAAccessUse:
            if (parameters->Length != 0) {
                status = OS_EINVALPARAMS;
                break;
            }

            status = SHMDeviceEndUse(operation, SHMRecordGetObject(record));
            if (status != OS_EOK) {
                ERROR("__EndMappingAccess: SHMDeviceEndUse resource %u failed: %u",
                      SHMRecordGetHandle(record), status);
            }
            break;
        default:
            status = OS_EINVALPARAMS;
            break;
    }

    // If the binding closes while this call is running, the caller already
    // confirmed the hardware finished this transfer. Stop confirmation waits for
    // this operation to finish before releasing memory.
    SHMDeviceOperationEnd(&operation);
    return status;
}

static const SHMRecordOps_t g_contextOps = {
    .Kind = SHMRecordKindDeviceContext,
    .Release = __ReleaseContext,
    .Cleanup = __CleanupContext,
    .CancelOperation = SHMDeviceOperationCancel
};

static const SHMRecordOps_t g_mappingOps = {
    .Kind = SHMRecordKindDeviceMapping,
    .Release = __UnmapMapping,
    .Cleanup = __CleanupMapping,
    .Begin = __BeginMappingAccess,
    .End = __EndMappingAccess,
    .CancelOperation = SHMDeviceOperationCancel
};

oserr_t
ScDmaOpenBound(
    _In_  uuid_t                            binding,
    _In_  const OSDmaBoundOpenParameters_t* userParameters,
    _Out_ uuid_t*                           contextOut)
{
    OSDmaBoundOpenParameters_t parameters;
    SHMRecord_t*               record;
    SHMDeviceContext_t*        context = NULL;
    oserr_t                    status;

    // The binding handle carries the device's registered rules, so drivers cannot
    // swap in their own ranges or cache policy, or raise the address limit.
    status = MemorySpaceCopyFromUser(&parameters, userParameters, sizeof(parameters));
    if (status != OS_EOK) {
        ERROR("ScDmaOpenBound: MemorySpaceCopyFromUser binding %u failed: %u", binding, status);
        return status;
    }

    status = SHMRecordCreate(&g_contextOps, &record);
    if (status != OS_EOK) {
        ERROR("ScDmaOpenBound: SHMRecordCreate binding %u failed: %u", binding, status);
        return status;
    }

    status = SHMDeviceContextPrepareBound(binding, &parameters, &context);
    if (status != OS_EOK) {
        ERROR("ScDmaOpenBound: SHMDeviceContextPrepareBound binding %u failed: %u", binding, status);
        goto error;
    }

    SHMRecordAttachObject(record, context);
    {
        uuid_t handle = SHMRecordGetHandle(record);
        status = MemorySpaceCopyToUser(contextOut, &handle, sizeof(handle));
    }
    if (status != OS_EOK) {
        ERROR("ScDmaOpenBound: MemorySpaceCopyToUser binding %u failed: %u", binding, status);
        goto error;
    }

    status = SHMDeviceContextPublishBound(context);
    if (status != OS_EOK) {
        ERROR("ScDmaOpenBound: SHMDeviceContextPublishBound binding %u failed: %u", binding, status);
        goto error;
    }

    // The context is now published under the group lock, and setting the record
    // to Idle cannot fail. If the binding closes right here, cleanup will still
    // see a valid context and cancel it cleanly.
    SHMRecordPublish(record);
    return OS_EOK;

error:
    SHMRecordAttachObject(record, NULL);
    SHMDeviceContextCancelBound(&context);
    SHMRecordRemove(record);
    return status;
}

static void
__MappingResult(
    _In_  SHMDeviceOperation_t*      operation,
    _In_  SHMRecord_t*               record,
    _Out_ struct OSDmaMappingResult* result)
{
    const struct DMASegment* segments;

    result->Handle = SHMRecordGetHandle(record);
    segments = SHMDeviceMappingSegments(operation, SHMRecordGetObject(record), &result->SegmentCount);
    memset(&result->InlineSegment, 0, sizeof(result->InlineSegment));
    if (result->SegmentCount == 1) {
        result->InlineSegment = segments[0];
    }
}

static oserr_t
__CreateMappingRecord(
    _In_  uuid_t        context,
    _Out_ SHMRecord_t** parentOut,
    _Out_ SHMRecord_t** recordOut)
{
    SHMRecord_t*          parent;
    SHMRecord_t*          record;
    SHMDeviceOperation_t* operation = NULL;
    oserr_t               status;

    status = SHMRecordBegin(context, &g_contextOps, &parent);
    if (status != OS_EOK) {
        return status;
    }

    status = SHMDeviceContextBeginOperation(parent, SHMRecordGetObject(parent), SHMDeviceOperationSubmit, &operation);
    if (status != OS_EOK) {
        SHMRecordEnd(parent);
        return status;
    }

    status = SHMRecordCreate(&g_mappingOps, &record);
    if (status != OS_EOK) {
        ERROR("__CreateMappingRecord: SHMRecordCreate context %u failed: %u", context, status);
        SHMDeviceOperationEnd(&operation);
        SHMRecordEnd(parent);
        return status;
    }

    *parentOut = parent;
    *recordOut = record;
    return OS_EOK;
}

static oserr_t
__PublishMapping(
    _In_  SHMRecord_t* parent,
    _In_  SHMRecord_t* record,
    _In_  const void*  result,
    _In_  size_t       size,
    _Out_ void*        userOut)
{
    SHMDeviceOperation_t* operation = SHMRecordGetPendingOperation(parent);
    oserr_t               status;

    status = MemorySpaceCopyToUser(userOut, result, size);
    if (status != OS_EOK) {
        ERROR("__PublishMapping: MemorySpaceCopyToUser mapping %u result failed: %u",
              SHMRecordGetHandle(record), status);
        return status;
    }

    status = SHMDeviceOperationCheck(operation);
    if (status != OS_EOK) {
        return status;
    }

    // Trace before we publish the mapping. Once it is idle, another syscall
    // may release it at any time.
    TRACE("__PublishMapping: publishing mapping %u, context %u",
          SHMRecordGetHandle(record), SHMRecordGetHandle(parent));
    SHMRecordPublish(record);

    SHMDeviceOperationEnd(&operation);
    SHMRecordEnd(parent);
    return OS_EOK;
}

static void
__RollbackMapping(
    _In_ SHMRecord_t* parent,
    _In_ SHMRecord_t* record,
    _In_ SHMHandle_t* buffer,
    _In_ oserr_t      status)
{
    SHMDeviceOperation_t* operation = SHMRecordGetPendingOperation(parent);
    oserr_t               cleanupStatus;

    // The device may already be able to use this mapping, because the failure
    // can come after its addresses were installed. Run cleanup now, while the
    // parent operation is still open. It stops new work from the same recovery
    // group and keeps the pages locked until the hardware is known to be stopped.
    // Waiting for the handle to be destroyed is not an option, since another
    // reference to it can delay that for a long time.
    cleanupStatus = SHMRecordCleanup(record);
    if (cleanupStatus != OS_EOK) {
        ERROR("__RollbackMapping: SHMRecordCleanup mapping %u failed: %u (original status %u)",
              SHMRecordGetHandle(record), cleanupStatus, status);
    }

    // The mapping holds its own reference to the buffer, so it stays alive
    // until recovery finishes. Only drop the CPU view that the allocation
    // created. The first error is the one returned to the caller.
    if (buffer != NULL && buffer->ID != UUID_INVALID) {
        cleanupStatus = SHMDetach(buffer);
        if (cleanupStatus != OS_EOK) {
            ERROR("__RollbackMapping: SHMDetach buffer %u failed: %u (original status %u)",
                  buffer->ID, cleanupStatus, status);
        }
    }

    SHMRecordRemove(record);
    SHMDeviceOperationEnd(&operation);
    SHMRecordEnd(parent);
}

oserr_t
ScDmaAllocate(
    _In_  uuid_t                        context,
    _In_  const struct DMARequirements* userRequirements,
    _Out_ struct OSDmaAllocationResult* resultOut)
{
    struct DMARequirements       requirements;
    struct OSDmaAllocationResult result = { 0 };
    SHMRecord_t*                 parent;
    SHMRecord_t*                 record;
    struct SHMDeviceMapping*     mapping = NULL;
    oserr_t                      status;

    TRACE("ScDmaAllocate(context=%u)", context);

    status = MemorySpaceCopyFromUser(
        &requirements,
        userRequirements,
        sizeof(struct DMARequirements)
    );
    if (status != OS_EOK) {
        ERROR("ScDmaAllocate: MemorySpaceCopyFromUser requirements for context %u failed: %u", context, status);
        return status;
    }

    status = __CreateMappingRecord(context, &parent, &record);
    if (status != OS_EOK) {
        return status;
    }

    status = SHMDeviceAllocate(
        SHMRecordGetPendingOperation(parent),
        SHMRecordGetObject(parent),
        &requirements,
        &result.Buffer,
        &mapping
    );
    if (status != OS_EOK) {
        ERROR("ScDmaAllocate: SHMDeviceAllocate context %u, length %zu failed: %u",
              context, requirements.Length, status);
        goto error;
    }
    SHMRecordAttachObject(record, mapping);

    __MappingResult(SHMRecordGetPendingOperation(parent), record, &result.Mapping);
    status = __PublishMapping(parent, record, &result, sizeof(result), resultOut);
    if (status == OS_EOK) {
        return status;
    }

error:
    __RollbackMapping(parent, record, &result.Buffer, status);
    return status;
}

oserr_t
ScDmaCreateStorage(
    _In_  uuid_t       context,
    _In_  size_t       length,
    _Out_ SHMHandle_t* handleOut)
{
    SHMRecord_t*          parent;
    SHMDeviceOperation_t* operation = NULL;
    SHMHandle_t           handle = { .ID = UUID_INVALID };
    oserr_t               status;
    oserr_t               cleanupStatus;

    TRACE("ScDmaCreateStorage(context=%u, length=%zu)", context, length);

    // The bound context is the permission to create this memory. Its cache
    // policy decides whether the storage is cached. A Submit token is refused
    // once the context's binding no longer accepts work.
    status = SHMRecordBegin(context, &g_contextOps, &parent);
    if (status != OS_EOK) {
        return status;
    }

    status = SHMDeviceContextBeginOperation(parent, SHMRecordGetObject(parent), SHMDeviceOperationSubmit, &operation);
    if (status != OS_EOK) {
        SHMRecordEnd(parent);
        return status;
    }

    status = SHMDeviceCreateStorage(operation, SHMRecordGetObject(parent), length, &handle);
    if (status != OS_EOK) {
        ERROR("ScDmaCreateStorage: SHMDeviceCreateStorage context %u, length %zu failed: %u",
              context, length, status);
        goto exit;
    }

    // Like ScDmaAllocate, the call fails if the binding stopped accepting work
    // while the storage was created.
    status = MemorySpaceCopyToUser(handleOut, &handle, sizeof(handle));
    if (status != OS_EOK) {
        ERROR("ScDmaCreateStorage: MemorySpaceCopyToUser buffer %u failed: %u", handle.ID, status);
    } else {
        status = SHMDeviceOperationCheck(operation);
        if (status != OS_EOK) {
            WARNING("ScDmaCreateStorage: context %u stopped accepting work, buffer %u is released: %u",
                    context, handle.ID, status);
        }
    }

    // The storage must not stay behind if the call fails, because the caller
    // ignores the handle then. Detaching drops the only reference. It unmaps
    // the storage and frees its pages, with the cache work that uncached
    // storage needs.
    if (status != OS_EOK) {
        cleanupStatus = SHMDetach(&handle);
        if (cleanupStatus != OS_EOK) {
            ERROR("ScDmaCreateStorage: SHMDetach buffer %u failed: %u (original status %u)",
                  handle.ID, cleanupStatus, status);
        }
    }

exit:
    SHMDeviceOperationEnd(&operation);
    SHMRecordEnd(parent);
    return status;
}

oserr_t
ScDmaMapShm(
    _In_  uuid_t                           context,
    _In_  uuid_t                           shm,
    _In_  const struct OSDmaMapParameters* userParameters,
    _Out_ struct OSDmaMappingResult*       resultOut)
{
    struct OSDmaMapParameters parameters;
    struct OSDmaMappingResult result;
    SHMRecord_t*              parent;
    SHMRecord_t*              record;
    struct SHMDeviceMapping*  mapping = NULL;
    enum SHMDeviceMappingKind kind;
    oserr_t                   status;

    TRACE("ScDmaMapShm(context=%u, shm=%u)", context, shm);

    status = MemorySpaceCopyFromUser(&parameters, userParameters, sizeof(parameters));
    if (status != OS_EOK) {
        ERROR("ScDmaMapShm: MemorySpaceCopyFromUser parameters for context %u, SHM %u failed: %u",
              context, shm, status);
        return status;
    }

    // Map the requested flags to the exact kernel mapping mode. Region and
    // persistent mappings always require direct original pages, and cannot be
    // combined with each other.
    switch (parameters.Flags) {
        case DMA_MAP_REQUIRE_DIRECT | DMA_MAP_REGIONS:
            kind = SHMDeviceMappingRegions;
            break;
        case DMA_MAP_REQUIRE_DIRECT | DMA_MAP_PERSISTENT:
            kind = SHMDeviceMappingPersistent;
            break;
        case DMA_MAP_REQUIRE_DIRECT:
            kind = SHMDeviceMappingStreamingDirect;
            break;
        case 0:
            kind = SHMDeviceMappingStreamingBounce;
            break;
        default:
            return OS_EINVALPARAMS;
    }

    status = __CreateMappingRecord(context, &parent, &record);
    if (status != OS_EOK) {
        return status;
    }

    {
        SHMDeviceMapRequest_t request = {
            .Offset = parameters.Offset,
            .Length = parameters.Length,
            .Direction = parameters.Direction,
            .Kind = kind,
            .Requirements = &parameters.Requirements
        };
        status = SHMDeviceMap(
            SHMRecordGetPendingOperation(parent),
            SHMRecordGetObject(parent),
            shm,
            &request,
            &mapping
        );
    }
    if (status != OS_EOK) {
        // A range too large for a translated bounce copy (OS_EBUFFER) and a
        // memory or device pool shortage (OS_EOOM) are results a driver can
        // meet on every request. The SHM device layer reports each of them
        // itself, so they are only traced here. A second error line for each
        // request would flood the log.
        //
        // A streaming request for the original pages only is refused with
        // OS_ENOENT when the device cannot reach them, and with
        // OS_ENOTSUPPORTED when they break the cache or alignment rules.
        // Drivers send it first and fall back to a bounce mapping on these
        // two results (see DMAMapSHMChunk), so it is traced too. The SHM
        // device layer logs the first bounce mapping of each context.
        if (status == OS_EBUFFER || status == OS_EOOM) {
            TRACE("ScDmaMapShm: SHMDeviceMap context %u, SHM %u, offset %zu, length %zu, direction %u refused: %u",
                  context, shm, parameters.Offset, parameters.Length, parameters.Direction, status);
        } else if (kind == SHMDeviceMappingStreamingDirect &&
                   (status == OS_ENOENT || status == OS_ENOTSUPPORTED)) {
            TRACE("ScDmaMapShm: SHMDeviceMap context %u, SHM %u, offset %zu, length %zu, direction %u cannot use the original pages: %u",
                  context, shm, parameters.Offset, parameters.Length, parameters.Direction, status);
        } else {
            ERROR("ScDmaMapShm: SHMDeviceMap context %u, SHM %u, offset %zu, length %zu, direction %u failed: %u",
                  context, shm, parameters.Offset, parameters.Length, parameters.Direction, status);
        }
        goto error;
    }
    SHMRecordAttachObject(record, mapping);

    __MappingResult(SHMRecordGetPendingOperation(parent), record, &result);
    status = __PublishMapping(parent, record, &result, sizeof(result), resultOut);
    if (status == OS_EOK) {
        return status;
    }

error:
    __RollbackMapping(parent, record, NULL, status);
    return status;
}

oserr_t
ScDmaGetSegments(
    _In_  uuid_t             mapping,
    _Out_ struct DMASegment* entries,
    _In_  uint32_t           capacity,
    _Out_ uint32_t*          countOut)
{
    SHMRecord_t*             record;
    SHMDeviceOperation_t*    operation = NULL;
    const struct DMASegment* segments;
    uint32_t                 count;
    oserr_t                  status;

    TRACE("ScDmaGetSegments(mapping=%u, capacity=%u, entries=%p)", mapping, capacity, entries);
    status = SHMRecordBegin(mapping, &g_mappingOps, &record);
    if (status != OS_EOK) {
        return status;
    }

    status = SHMDeviceMappingBeginOperation(
        record,
        SHMRecordGetObject(record),
        SHMDeviceOperationSubmit,
        &operation
    );
    if (status != OS_EOK) {
        goto exit;
    }

    segments = SHMDeviceMappingSegments(
        operation,
        SHMRecordGetObject(record),
        &count
    );
    if (segments == NULL) {
        // An earlier release may have stopped halfway through removing the
        // device addresses. In this case we keep the handle so the cleanup can
        // be retried, but the segments must not be handed out again.
        status = OS_EBUSY;
        goto exit;
    }

    status = MemorySpaceCopyToUser(countOut, &count, sizeof(count));
    if (status != OS_EOK) {
        ERROR("ScDmaGetSegments: MemorySpaceCopyToUser count for mapping %u failed: %u", mapping, status);
        goto exit;
    }

    if (entries == NULL) {
        goto exit;
    }

    if (capacity < count) {
        TRACE("ScDmaGetSegments: mapping %u needs %u segments, capacity %u", mapping, count, capacity);
        status = OS_EBUFFER;
        goto exit;
    }

    status = MemorySpaceCopyToUser(entries, segments, count * sizeof(*segments));
    if (status != OS_EOK) {
        ERROR("ScDmaGetSegments: MemorySpaceCopyToUser %u segments for mapping %u failed: %u", count, mapping, status);
        goto exit;
    }

exit:
    if (status == OS_EOK) {
        status = SHMDeviceOperationCheck(operation);
    }
    SHMDeviceOperationEnd(&operation);
    SHMRecordEnd(record);
    return status;
}
