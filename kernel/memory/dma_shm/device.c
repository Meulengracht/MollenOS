/**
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
 * DMA/SHM bridge mapping setup, shared device-pool allocation, storage
 * creation, and segment queries. Validates SHM permissions, prepares and
 * installs DMA address mappings, and links mappings onto their device context.
 */

//#define __TRACE

#include <debug.h>
#include <handles/global.h>
#include <limits.h>
#include <memoryspace.h>
#include <shm/access.h>
#include <shm/device.h>
#include <shm/shm.h>
#include <shm/view.h>
#include <utils/align.h>

#include "private.h"

/**
 * @brief The size and limits to ask the device pool for, and how to map the result.
 *
 * Length is the number of bytes to allocate. PhysicalAlignment and
 * PhysicalBoundary are limits on the physical address, where zero means no
 * limit. MapRequirements applies to the device address and is only used when
 * HasMapRequirements is set.
 */
struct __AllocationPlan {
    size_t                    Length;
    size_t                    PhysicalAlignment;
    size_t                    PhysicalBoundary;
    struct DMAMapRequirements MapRequirements;
    bool                      HasMapRequirements;
};

static bool
__MapRequirementsValid(
    _In_ const struct DMAMapRequirements* requirements,
    _In_ size_t                           length)
{
    if (requirements == NULL) {
        return true;
    }

    if (!IsZeroOrPowerOfTwo64(requirements->AddressAlignment) ||
        !IsZeroOrPowerOfTwo64(requirements->LengthAlignment)) {
        return false;
    }

    return requirements->LengthAlignment == 0 ||
        (length & (requirements->LengthAlignment - 1)) == 0;
}

static oserr_t
__CheckBufferKind(
    _In_ const struct SHMBuffer*        buffer,
    _In_ const struct SHMDeviceContext* context,
    _In_ enum SHMDeviceMappingKind      kind)
{
    if (kind != SHMDeviceMappingShared) {
        return OS_EOK;
    }

    // Shared mappings never sync caches, so the CPU and the device must see
    // the same memory with no stale cached copies in between. Only device pool
    // allocations record the cache setting used by every CPU mapping of the
    // same pages, so other buffers are refused. A non-coherent device (one that
    // does not see the CPU caches) cannot safely share pages the CPU caches.
    if (!SHMBufferIsDevicePool(buffer)) {
        return OS_ENOTSUPPORTED;
    }

    if (!SHMBufferUncached(buffer) && context->CachePolicy == SHMDeviceCacheNonCoherent) {
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

/**
 * @brief Check the arguments of a map request before any reference is taken.
 *
 * @return OS_EOK, OS_EINVALPARAMS for a bad argument or an invalid operation
 *         token, or OS_EBUSY if *mappingOut already holds a mapping.
 */
static oserr_t
__CheckMapRequest(
    _In_ SHMDeviceOperation_t*        operation,
    _In_ struct SHMDeviceContext*     context,
    _In_ const SHMDeviceMapRequest_t* request,
    _In_ struct SHMDeviceMapping**    mappingOut)
{
    if (context == NULL || request == NULL || mappingOut == NULL) {
        return OS_EINVALPARAMS;
    }

    // The output slot must be empty. Otherwise the existing mapping would be
    // lost.
    if (*mappingOut != NULL) {
        WARNING("__CheckMapRequest: context %p already has a mapping %p in the output slot",
                context, *mappingOut);
        return OS_EBUSY;
    }

    // The token is created by the kernel before the call, so a bad one means
    // the caller broke the calling rules.
    if (!SHMDeviceOperationIsValid(operation, context, NULL, SHMDeviceOperationSubmit)) {
        WARNING("__CheckMapRequest: context %p operation %p is not a valid submit token",
                context, operation);
        return OS_EINVALPARAMS;
    }

    if (!__MapRequirementsValid(request->Requirements, request->Length)) {
        return OS_EINVALPARAMS;
    }

    // Cache work depends on the direction, so reject unknown values here.
    if (request->Direction != DMAToDevice && request->Direction != DMAFromDevice &&
        request->Direction != DMABidirectional) {
        return OS_EINVALPARAMS;
    }

    switch (request->Kind) {
        case SHMDeviceMappingStreamingBounce:
        case SHMDeviceMappingStreamingDirect:
        case SHMDeviceMappingPersistent:
        case SHMDeviceMappingShared:
        case SHMDeviceMappingRegions:
            return OS_EOK;
        default:
            return OS_EINVALPARAMS;
    }
}

/**
 * @brief Take a reference on the SHM buffer and check that it can be mapped.
 *
 * The reference keeps the pages allocated for as long as the device may use
 * them, because SHM frees a buffer's pages when the last reference is
 * released. On success the caller holds the reference in source and must
 * release it. On failure no reference is held.
 */
static oserr_t
__AcquireSource(
    _In_  struct SHMDeviceContext*     context,
    _In_  uuid_t                       shmID,
    _In_  const SHMDeviceMapRequest_t* request,
    _Out_ struct SHMReference*         source)
{
    unsigned int scope;
    oserr_t      status;

    status = SHMResolve(shmID, source);
    if (status != OS_EOK) {
        TRACE("__AcquireSource: SHMResolve buffer %u failed: %u", shmID, status);
        return OS_ENOENT;
    }

    // Buffers created with SHM_REGIONS must use SHMDeviceMappingRegions, and
    // ordinary buffers cannot use that mapping kind.
    if (SHMBufferHasRegions(source->Buffer) != (request->Kind == SHMDeviceMappingRegions)) {
        status = OS_ENOTSUPPORTED;
        goto release;
    }

    // The handle must allow the kind of access the device will do.
    scope = request->Direction == DMAToDevice ? GrantTokenScopeRead : GrantTokenScopeWrite;
    if (request->Direction == DMABidirectional) {
        scope |= GrantTokenScopeRead;
    }

    if ((source->Scope & scope) != scope) {
        status = OS_EPERMISSIONS;
        goto release;
    }

    if (request->Length == 0 || !RangeContains(0, source->Length, request->Offset, request->Length)) {
        status = OS_EINVALPARAMS;
        goto release;
    }

    status = __CheckBufferKind(source->Buffer, context, request->Kind);
    if (status != OS_EOK) {
        goto release;
    }
    return OS_EOK;

release:
    // These refusals come from the caller's request, so they are only traced.
    TRACE("__AcquireSource: buffer %u refused for offset %zu, length %zu: %u",
          shmID, request->Offset, request->Length, status);
    ReleaseGlobalHandleChecked(source->GlobalHandleID, __func__);
    return status;
}

/**
 * @brief Create a device mapping for a range of a SHM buffer.
 *
 * The order of the steps matters:
 * 1. Check the arguments, then take a reference on the buffer.
 * 2. Take a reference on the context and prepare the mapping.
 * 3. Link the mapping into the context so cancellation can find it.
 * 4. Install the mapping in the address space.
 * 5. Mark the mapping Ready. Only now may the caller use it.
 */
static oserr_t
__MapBuffer(
    _In_     SHMDeviceOperation_t*         operation,
    _In_     struct SHMDeviceContext*      context,
    _In_     uuid_t                        shmID,
    _In_     const SHMDeviceMapRequest_t*  request,
    _In_Opt_ const struct DMARequirements* allocationRequirements,
    _InOut_  struct SHMDeviceMapping**     mappingOut)
{
    SHMDeviceMapRequest_t    resolvedRequest;
    struct SHMReference      source;
    struct SHMDeviceMapping* mapping = NULL;
    oserr_t                  status;
    oserr_t                  cleanupStatus;

    status = __CheckMapRequest(operation, context, request, mappingOut);
    if (status != OS_EOK) {
        return status;
    }

    status = __AcquireSource(context, shmID, request, &source);
    if (status != OS_EOK) {
        return status;
    }

    // Range reservations for the CPU and the device are tracked by position
    // in the backing buffer. The caller's offset is relative to its own handle,
    // which can cover only part of the buffer, so add the handle's start here.
    resolvedRequest = *request;
    resolvedRequest.Offset += source.Offset;

    // Take a context reference. The mapping needs the context for as long as
    // its segments can be read.
    status = SHMDeviceContextAcquire(context);
    if (status != OS_EOK) {
        ERROR("__MapBuffer: SHMDeviceContextAcquire context %p buffer %u failed: %u",
              context, source.GlobalHandleID, status);
        goto release;
    }

    status = SHMDeviceMappingPrepare(
        source.Buffer,
        context,
        &resolvedRequest,
        allocationRequirements,
        &mapping
    );
    if (status != OS_EOK) {
        // The preparation logs the reason for the failure.
        SHMDeviceContextRelease(&context);
        goto release;
    }

    mapping->Access.ReferenceID = source.GlobalHandleID;
    mapping->Access.Scope = source.Scope;

    // Link the mapping before installing it, so that cancellation can find it
    // with its source grant already set. The context operation keeps the stop
    // cleanup from running until this function has finished.
    SHMDeviceMappingLink(mapping);
    status = SHMDeviceOperationCheck(operation);
    if (status != OS_EOK) {
        goto abandon;
    }

    // From here on, a failure may still leave the device able to reach the
    // pages. Do not retry with bounce pages and do not free the pages on the
    // normal error path.
    status = DMAAddressMappingInstall(mapping->AddressMapping);
    if (status != OS_EOK) {
        ERROR("__MapBuffer: DMAAddressMappingInstall buffer %u failed: %u",
              source.GlobalHandleID, status);
        goto abandon;
    }

    status = SHMDeviceOperationCheck(operation);
    if (status != OS_EOK) {
        goto abandon;
    }

    // Cancellation reads State under MappingLock, even while this operation is
    // still counted. Set Ready under that lock and leave Access alone.
    MutexLock(&context->MappingLock);
    mapping->State = SHMDeviceMappingReady;
    MutexUnlock(&context->MappingLock);
    TRACE("__MapBuffer: mapping %p ready for buffer %u, offset %zu, length %zu",
          mapping, source.GlobalHandleID, resolvedRequest.Offset, resolvedRequest.Length);
    *mappingOut = mapping;
    return OS_EOK;

abandon:
    // Once linked, even a Preparing mapping can be locked by a cancellation.
    // Hand the references over to recovery.
    cleanupStatus = SHMDeviceAbandon(&mapping);
    if (cleanupStatus != OS_EOK) {
        ERROR("__MapBuffer: SHMDeviceAbandon buffer %u failed: %u (original status %u)",
              source.GlobalHandleID, cleanupStatus, status);
    }
    return status;

release:
    ReleaseGlobalHandleChecked(source.GlobalHandleID, __func__);
    return status;
}

oserr_t
SHMDeviceMap(
    _In_    SHMDeviceOperation_t*        operation,
    _In_    struct SHMDeviceContext*     context,
    _In_    uuid_t                       shmID,
    _In_    const SHMDeviceMapRequest_t* request,
    _InOut_ struct SHMDeviceMapping**    mappingOut)
{
    return __MapBuffer(operation, context, shmID, request, NULL, mappingOut);
}

/**
 * @brief Check that the requested allocation limits make sense.
 */
static bool
__RequirementsValid(
    _In_ const struct DMARequirements* requirements)
{
    if (requirements->Length == 0) {
        return false;
    }

    if (!IsZeroOrPowerOfTwo64(requirements->Alignment) ||
        !IsZeroOrPowerOfTwo64(requirements->Boundary)) {
        return false;
    }

    // A contiguous allocation longer than the boundary would have to cross it,
    // so it can never fit.
    if (requirements->Contiguous && requirements->Boundary != 0) {
        return requirements->Length <= requirements->Boundary;
    }
    return true;
}

/**
 * @brief Plan an allocation for a context that has an IOMMU.
 */
static oserr_t
__PlanTranslatedAllocation(
    _In_  const struct DMARequirements* requirements,
    _In_  uint64_t                      granularity,
    _In_  size_t                        pageSize,
    _Out_ struct __AllocationPlan*      plan)
{
    size_t allocationUnit;

    if (granularity > SIZE_MAX) {
        return OS_ENOTSUPPORTED;
    }

    allocationUnit = granularity > pageSize ? (size_t)granularity : pageSize;
    if (requirements->Length > SIZE_MAX - (allocationUnit - 1)) {
        return OS_EOVERFLOW;
    }

    plan->Length = DIVUP(requirements->Length, allocationUnit) * allocationUnit;
    if (requirements->Boundary != 0 && plan->Length > requirements->Boundary) {
        return OS_ENOTSUPPORTED;
    }

    plan->PhysicalAlignment = (size_t)granularity;
    plan->PhysicalBoundary = 0;

    // The device sees the buffer as one segment. Request the larger of
    // alignment and boundary as the address alignment so the segment cannot
    // cross a boundary.
    plan->MapRequirements.AddressAlignment = requirements->Alignment;
    if (requirements->Boundary > plan->MapRequirements.AddressAlignment) {
        plan->MapRequirements.AddressAlignment = requirements->Boundary;
    }
    plan->HasMapRequirements = true;
    return OS_EOK;
}

/**
 * @brief Plan an allocation for a context without an IOMMU.
 */
static oserr_t
__PlanDirectAllocation(
    _In_  const struct DMARequirements* requirements,
    _In_  size_t                        pageSize,
    _Out_ struct __AllocationPlan*      plan)
{
    if (requirements->Length > SIZE_MAX - pageSize) {
        return OS_EINVALPARAMS;
    }

    plan->Length = DIVUP(requirements->Length, pageSize) * pageSize;
    plan->PhysicalAlignment = (size_t)requirements->Alignment;
    plan->PhysicalBoundary = (size_t)requirements->Boundary;
    plan->HasMapRequirements = false;
    return OS_EOK;
}

oserr_t
SHMDeviceAllocate(
    _In_    SHMDeviceOperation_t*         operation,
    _In_    struct SHMDeviceContext*      context,
    _In_    const struct DMARequirements* requirements,
    _Out_   SHMHandle_t*                  bufferOut,
    _InOut_ struct SHMDeviceMapping**     mappingOut)
{
    struct SHMDeviceMapping* mapping = NULL;
    struct __AllocationPlan  plan = { 0 };
    SHMDeviceMapRequest_t    request;
    SHMHandle_t              handle;
    size_t                   pageSize = GetMemorySpacePageSize();
    uint64_t                 granularity;
    oserr_t                  status;
    oserr_t                  cleanupStatus;

    if (context == NULL || requirements == NULL || bufferOut == NULL || mappingOut == NULL) {
        return OS_EINVALPARAMS;
    }

    if (!SHMDeviceOperationIsValid(operation, context, NULL, SHMDeviceOperationSubmit)) {
        return OS_EINVALPARAMS;
    }

    if (*mappingOut != NULL) {
        WARNING("SHMDeviceAllocate: context %p already has a mapping %p in the output slot",
                context, *mappingOut);
        return OS_EBUSY;
    }

    if (!__RequirementsValid(requirements)) {
        return OS_EINVALPARAMS;
    }

    granularity = DMAAddressSpaceGetGranularity(context->AddressSpace);
    if (granularity != 0) {
        status = __PlanTranslatedAllocation(requirements, granularity, pageSize, &plan);
    } else {
        status = __PlanDirectAllocation(requirements, pageSize, &plan);
    }
    if (status != OS_EOK) {
        WARNING("SHMDeviceAllocate: context %p cannot plan %zu bytes (granularity %llu): %u",
                context, (size_t)requirements->Length, (unsigned long long)granularity, status);
        return status;
    }

    status = SHMCreateDeviceBuffer(
        plan.Length,
        plan.PhysicalAlignment,
        plan.PhysicalBoundary,
        &handle
    );
    if (status != OS_EOK) {
        ERROR("SHMDeviceAllocate: SHMCreateDeviceBuffer length %zu failed: %u", plan.Length, status);
        return status;
    }

    request = (SHMDeviceMapRequest_t) {
        .Offset = 0,
        .Length = handle.Length,
        .Direction = DMABidirectional,
        .Kind = SHMDeviceMappingShared,
        .Requirements = plan.HasMapRequirements ? &plan.MapRequirements : NULL
    };
    status = __MapBuffer(operation, context, handle.ID, &request, requirements, &mapping);
    if (status != OS_EOK) {
        ERROR("SHMDeviceAllocate: __MapBuffer buffer %u failed: %u", handle.ID, status);
        goto detach;
    }

    TRACE("SHMDeviceAllocate: buffer %u, length %zu mapped as %p", handle.ID, plan.Length, mapping);
    *bufferOut = handle;
    *mappingOut = mapping;
    return OS_EOK;

detach:
    cleanupStatus = SHMDetach(&handle);
    if (cleanupStatus != OS_EOK) {
        ERROR("SHMDeviceAllocate: SHMDetach buffer %u failed: %u (mapping status %u)",
              handle.ID, cleanupStatus, status);
    }
    return status;
}

/**
 * @brief Choose the CPU cache policy of storage that a context's device shares.
 */
static oserr_t
__StorageCachePolicy(
    _In_  const struct SHMDeviceContext* context,
    _Out_ enum SHMCpuCachePolicy*        cpuCacheOut)
{
    switch (context->CachePolicy) {
        case SHMDeviceCacheNonCoherent: {
            *cpuCacheOut = SHMCpuCacheUncached;
        } break;

        case SHMDeviceCacheCoherent: {
            *cpuCacheOut = SHMCpuCacheCached;
        } break;

        default: {
            WARNING("__StorageCachePolicy: context %p has cache policy %u, no storage policy fits",
                    context, (unsigned int)context->CachePolicy);
            return OS_ENOTSUPPORTED;
        }
    }
    return OS_EOK;
}

oserr_t
SHMDeviceCreateStorage(
    _In_  SHMDeviceOperation_t*    operation,
    _In_  struct SHMDeviceContext* context,
    _In_  size_t                   size,
    _Out_ SHMHandle_t*             bufferOut)
{
    enum SHMCpuCachePolicy cpuCache;
    oserr_t                status;

    if (context == NULL || bufferOut == NULL || size == 0) {
        return OS_EINVALPARAMS;
    }

    // The Submit token proves that the context is bound and its binding still
    // accepts new work. It is the only permission check for this memory.
    if (!SHMDeviceOperationIsValid(operation, context, NULL, SHMDeviceOperationSubmit)) {
        return OS_EINVALPARAMS;
    }

    status = __StorageCachePolicy(context, &cpuCache);
    if (status != OS_EOK) {
        return status;
    }

    status = SHMCreateStorage(size, cpuCache, bufferOut);
    if (status != OS_EOK) {
        ERROR("SHMDeviceCreateStorage: SHMCreateStorage context %p, size %zu, policy %u failed: %u",
              context, size, (unsigned int)cpuCache, status);
        return status;
    }

    TRACE("SHMDeviceCreateStorage: context %p, buffer %u, size %zu, policy %u",
          context, bufferOut->ID, size, (unsigned int)cpuCache);
    return OS_EOK;
}

const struct DMASegment*
SHMDeviceMappingSegments(
    _In_  SHMDeviceOperation_t*          operation,
    _In_  const struct SHMDeviceMapping* mapping,
    _Out_ uint32_t*                      countOut)
{
    const struct DMASegment* segments;
    uint32_t                 count;

    // Return the stored segments only while the device addresses are still
    // usable. Once release starts, the caller must not use them, so return
    // nothing. A token for this mapping or for its context is accepted.
    if (mapping == NULL || countOut == NULL) {
        return NULL;
    }

    if (!SHMDeviceOperationIsValid(operation, mapping->Context, mapping, SHMDeviceOperationSubmit) &&
        !SHMDeviceOperationIsValid(operation, mapping->Context, NULL, SHMDeviceOperationSubmit)) {
        *countOut = 0;
        return NULL;
    }

    if (mapping->State != SHMDeviceMappingReady) {
        *countOut = 0;
        return NULL;
    }

    // A translated bounce mapping reaches whole granules, but only the payload
    // belongs to the request. Publish that one segment instead of the padded
    // span, so the driver never programs the private padding.
    if (__SHMDeviceMappingIsTranslatedBounce(mapping)) {
        segments = &mapping->Stream.PayloadSegment;
        count = 1;
    } else {
        segments = DMAAddressMappingSegments(mapping->AddressMapping, &count);
    }

    // The IOMMU unit can fail after the token was accepted. Check again before
    // handing out the segment list.
    if (SHMDeviceOperationCheck(operation) != OS_EOK) {
        *countOut = 0;
        return NULL;
    }

    *countOut = count;
    return segments;
}
