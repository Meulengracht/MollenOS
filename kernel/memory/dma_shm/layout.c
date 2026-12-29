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
 * Builds the device layout of a mapping. The layout is everything the device
 * needs to reach a buffer range: the physical extents (blocks of RAM), any
 * temporary bounce pages, and the device segments (the address ranges the
 * driver programs into hardware).
 *
 * Bounce planning, pool allocation, and release live in bounce.c. Checking the
 * caller's access rights, linking the mapping to its context, and installing it
 * in the IOMMU happen in device.c.
 */

//#define __TRACE

#include <arch/cache.h>
#include <assert.h>
#include <debug.h>
#include <heap.h>
#include <limits.h>
#include <memoryspace.h>
#include <shm/access.h>
#include <shm/buffer.h>
#include <shm/device.h>
#include <string.h>

#include "private.h"
#include "regions.h"

/**
 * @brief Working state while a mapping is being prepared.
 *
 * Extents describes the memory the device will use: either the buffer's own
 * pages or bounce storage once bounce is prepared. BounceReason is
 * SHMDeviceBounceReasonNone while using the original pages, and identifies why
 * bounce storage was selected otherwise. BouncePlan holds the translated bounce
 * sizes once planned. AddressMapping holds the device addresses built from
 * Extents. PayloadSegment is the segment a translated bounce mapping publishes.
 * When preparation fails, __ReleaseLayout frees everything here. On success the
 * mapping takes over Extents, Bounce, PayloadSegment and AddressMapping.
 */
struct __MappingLayout {
    SHMSG_t*                   Extents;
    int                        ExtentCount;
    enum SHMDeviceBounceReason BounceReason;
    SHMDeviceBouncePlan_t      BouncePlan;
    SHMDeviceBounce_t          Bounce;
    struct DMASegment          PayloadSegment;
    struct DMAAddressMapping*  AddressMapping;
};

/**
 * @brief Check whether cache work on this range would also hit bytes outside it.
 *
 * A cache line is the smallest block the CPU cache handles, commonly 64 bytes.
 * Before a non-coherent device writes, the CPU must discard (invalidate) every
 * cache line that covers the range. If a line reaches past the range, that
 * would also throw away recent CPU writes to the neighboring bytes. The caller
 * uses bounce pages for such ranges. Coherent devices and uncached pool memory
 * need no cache work. When the device only reads, the CPU writes cached data
 * back to RAM and keeps the lines, so neighboring bytes are safe.
 *
 * @param offset Start of the range, counted from the start of the buffer.
 * @return true if the range needs bounce pages because of shared cache lines.
 */
static bool
__SharesCacheLines(
    _In_ const struct SHMBuffer*        buffer,
    _In_ const struct SHMDeviceContext* context,
    _In_ size_t                         offset,
    _In_ size_t                         length,
    _In_ enum DMADirection              direction)
{
    size_t line;
    size_t start;

    if (context->CachePolicy == SHMDeviceCacheCoherent || direction == DMAToDevice) {
        return false;
    }

    if (SHMBufferUncached(buffer)) {
        return false;
    }

    // Pages start on cache line boundaries, so only the position inside the
    // buffer's pages decides the alignment.
    line = ArchDataCacheLineSize();
    start = SHMBufferGetOffset(buffer) + offset;
    return start % line != 0 || length % line != 0;
}

/**
 * @brief Decide whether a range with a cache line conflict can use bounce pages.
 *
 * Only bounce mappings can. Direct-only mappings fail with OS_ENOTSUPPORTED.
 * An address or segment error from the original pages is reported ahead of
 * that, and any other error passes through unchanged.
 */
static oserr_t
__CheckCacheLineFallback(
    _In_     struct SHMDeviceContext*         context,
    _In_     const SHMSG_t*                   extents,
    _In_     int                              extentCount,
    _In_     enum SHMDeviceMappingKind        kind,
    _In_Opt_ const struct DMAMapRequirements* requirements)
{
    oserr_t status;

    // Check the original pages first, so an address or segment problem is
    // reported ahead of the cache line problem. A bounce mapping can fix all
    // of them, so it carries on.
    status = DMAAddressSpaceCheckDirectExtents(
        context->AddressSpace,
        extents,
        extentCount,
        context->AddressLimit,
        requirements
    );
    if (status != OS_EOK &&
        status != OS_ENOENT &&
        status != OS_ENOTSUPPORTED) {
        ERROR("__CheckCacheLineFallback: DMAAddressSpaceCheckDirectExtents context %p failed: %u",
              context, status);
        return status;
    }

    if (kind == SHMDeviceMappingStreamingBounce) {
        return OS_EOK;
    }

    // The caller asked for the original pages only, and they cannot be used.
    // This is an expected answer, and ScDmaMapShm logs it when it is an error.
    TRACE("__CheckCacheLineFallback: context %p mapping kind %u cannot use bounce pages (walk status %u)",
          context, (unsigned int)kind, status);
    return status == OS_EOK ? OS_ENOTSUPPORTED : status;
}

/**
 * @brief Check whether the original pages are whole IOMMU granules that match
 *        the requested range exactly.
 *
 * The IOMMU maps only whole granules, so each extent must start on a granule
 * boundary and cover whole granules. The original pages are never rounded up.
 * The caller may have access to only part of a larger buffer, and the extra
 * bytes would expose the rest of it. The extents must also add up to exactly
 * the requested length. Subtracting from the remaining length as we go avoids
 * overflow in the sum. Nothing is logged here, because a range that is not
 * whole granules is a normal reason to bounce.
 *
 * @return true if the extents are whole granules covering exactly length bytes.
 */
static bool
__IsWholeGranules(
    _In_ const SHMSG_t* extents,
    _In_ int            count,
    _In_ size_t         length,
    _In_ uint64_t       granule)
{
    size_t   remaining = length;
    uint64_t mask = granule - 1;

    for (int i = 0; i < count; i++) {
        if ((extents[i].Address & mask) != 0 || extents[i].Length == 0 ||
            (extents[i].Length & mask) != 0 || extents[i].Length > remaining) {
            return false;
        }
        remaining -= extents[i].Length;
    }
    return remaining == 0;
}

/**
 * @brief Check whether any extent reaches above an inclusive physical limit.
 *
 * The last byte is compared by subtracting from the limit, so the check works
 * for an extent that ends at the very top of the address space.
 */
static bool
__ReachesAbove(
    _In_ const SHMSG_t* extents,
    _In_ int            count,
    _In_ uint64_t       limit)
{
    for (int i = 0; i < count; i++) {
        uint64_t address = extents[i].Address;

        if (address > limit || extents[i].Length - 1 > limit - address) {
            return true;
        }
    }
    return false;
}

/**
 * @brief Check the device addresses of an allocation against the requirements.
 *
 * The pool already checked the physical addresses. The device can see them at
 * different addresses, or split into several pieces, so the requirements are
 * checked again on the device layout before the mapping is made.
 *
 * @return OS_EOK, or OS_ENOTSUPPORTED if the layout is not one segment when
 *         that is required, or breaks the alignment or boundary rule.
 */
static oserr_t
__CheckRequirements(
    _In_ const struct DMAAddressMapping* mapping,
    _In_ const struct DMARequirements*   requirements)
{
    const struct DMASegment* segments;
    uint32_t                 count;

    segments = DMAAddressMappingSegments(mapping, &count);
    if (requirements->Contiguous && count != 1) {
        WARNING("__CheckRequirements: allocation needs one segment but has %u", count);
        return OS_ENOTSUPPORTED;
    }

    // Check the alignment of the first device address.
    if (requirements->Alignment != 0 && (segments[0].Address & (requirements->Alignment - 1)) != 0) {
        WARNING("__CheckRequirements: device address %llx breaks alignment %llu",
                (unsigned long long)segments[0].Address, (unsigned long long)requirements->Alignment);
        return OS_ENOTSUPPORTED;
    }

    // A segment must not cross a boundary. It crosses one when its first and
    // last byte fall in different boundary-sized blocks. The upper address bits
    // tell which block a byte is in.
    for (uint32_t i = 0; requirements->Boundary != 0 && i < count; i++) {
        const struct DMASegment* segment = &segments[i];
        uint64_t                 last = segment->Address + (segment->Length - 1);
        if (((segment->Address ^ last) & ~(requirements->Boundary - 1)) != 0) {
            WARNING("__CheckRequirements: segment %u (address %llx) crosses boundary %llu",
                    i, (unsigned long long)segment->Address, (unsigned long long)requirements->Boundary);
            return OS_ENOTSUPPORTED;
        }
    }
    return OS_EOK;
}

/**
 * @brief Decide from the buffer's own pages whether a direct mapping needs
 *        bounce pages.
 *
 * Sets BounceReason when cache lines are shared with neighboring bytes. Nothing
 * is allocated here. A mapping that cannot use bounce pages fails now, before
 * any work is done. Other reasons to bounce in a direct context show up only
 * when the device addresses are built, see __BuildLayout.
 *
 * @return OS_EOK, or OS_ENOTSUPPORTED if the pages cannot be used as they are
 *         and this mapping cannot use bounce pages. Address and segment errors
 *         from the original pages are returned unchanged.
 */
static oserr_t
__DecideDirectBounce(
    _In_     struct SHMBuffer*                buffer,
    _In_     struct SHMDeviceContext*         context,
    _In_     size_t                           offset,
    _In_     size_t                           length,
    _In_     enum DMADirection                direction,
    _In_     enum SHMDeviceMappingKind        kind,
    _In_Opt_ const struct DMAMapRequirements* requirements,
    _InOut_  struct __MappingLayout*          layout)
{
    if (!__SharesCacheLines(buffer, context, offset, length, direction)) {
        return OS_EOK;
    }
    layout->BounceReason = SHMDeviceBounceReasonSharedCacheLines;

    // Check the original pages before allocating bounce pages for the cache
    // line problem. A mapping kind that cannot use bounce pages fails here.
    return __CheckCacheLineFallback(
        context,
        layout->Extents,
        layout->ExtentCount,
        kind,
        requirements
    );
}

// Find the first reason the original pages cannot be used in a translated
// context, or SHMDeviceBounceReasonNone when they can.
static enum SHMDeviceBounceReason
__FindTranslatedBounceReason(
    _In_ struct SHMBuffer*        buffer,
    _In_ struct SHMDeviceContext* context,
    _In_ size_t                   offset,
    _In_ size_t                   length,
    _In_ enum DMADirection        direction,
    _In_ uint64_t                 granularity,
    _In_ const SHMSG_t*           extents,
    _In_ int                      extentCount)
{
    if (!__IsWholeGranules(extents, extentCount, length, granularity)) {
        return SHMDeviceBounceReasonPartialGranules;
    }

    if (__ReachesAbove(extents, extentCount, DMAAddressSpaceGetPhysicalLimit(context->AddressSpace))) {
        return SHMDeviceBounceReasonAbovePhysicalLimit;
    }

    // An exact granule layout starts on a granule boundary and covers whole
    // granules, and a granule is never smaller than a cache line. This check
    // stays as a guard in case either of those ever changes.
    if (__SharesCacheLines(buffer, context, offset, length, direction)) {
        return SHMDeviceBounceReasonSharedCacheLines;
    }
    return SHMDeviceBounceReasonNone;
}

/**
 * @brief Decide from the buffer's own pages whether a translated mapping needs
 *        bounce storage.
 *
 * The original pages can be used when they are whole granules that match the
 * range, lie at or below the IOMMU unit's physical limit, and share no cache
 * line with bytes outside the range. Otherwise a streaming mapping that allows
 * bounce copies the whole range through private storage. Its storage is
 * planned here, so the size limit applies before anything is allocated. This
 * is the only place a translated layout is chosen. A failure after this point
 * is returned to the caller and never retried with another layout.
 *
 * Other mapping kinds cannot bounce. Pages that are not whole granules or that
 * share cache lines fail with OS_ENOTSUPPORTED. Pages above the physical limit
 * fail with OS_ENOENT for a streaming request for the original pages only
 * (SHMDeviceMappingStreamingDirect), because the device cannot reach them.
 * Persistent and region mappings of such pages are left to the address core,
 * which rejects them with OS_EINVALPARAMS when it prepares them.
 *
 * @return OS_EOK, OS_ENOTSUPPORTED for a kind that cannot bounce, OS_ENOENT
 *         for a streaming direct request above the physical limit, or the
 *         error from planning the bounce storage, including OS_EBUFFER for a
 *         mapping above SHM_DEVICE_TRANSLATED_BOUNCE_LIMIT.
 */
static oserr_t
__DecideTranslatedBounce(
    _In_    struct SHMBuffer*         buffer,
    _In_    struct SHMDeviceContext*  context,
    _In_    size_t                    offset,
    _In_    size_t                    length,
    _In_    enum DMADirection         direction,
    _In_    enum SHMDeviceMappingKind kind,
    _In_    uint64_t                  granularity,
    _InOut_ struct __MappingLayout*   layout)
{
    enum SHMDeviceBounceReason reason;
    oserr_t                    status;

    reason = __FindTranslatedBounceReason(
        buffer,
        context,
        offset,
        length,
        direction,
        granularity,
        layout->Extents,
        layout->ExtentCount
    );
    if (reason == SHMDeviceBounceReasonNone) {
        return OS_EOK;
    }

    if (kind == SHMDeviceMappingStreamingBounce) {
        layout->BounceReason = reason;
        status = SHMDeviceBouncePlanTranslated(
            length,
            granularity,
            GetMemorySpacePageSize(),
            &layout->BouncePlan
        );
        if (status == OS_EBUFFER) {
            SHMDeviceBounceReportLimitRefusal(context, length, &layout->BouncePlan);
        }
        return status;
    }

    // A streaming request for the original pages only gets OS_ENOENT, the
    // answer DMAMapSHMDirect gives when the device cannot reach the pages.
    // DMAMapSHMChunk falls back to a bounce mapping on it. Persistent and
    // region mappings go on to the address core, which rejects the pages.
    if (reason == SHMDeviceBounceReasonAbovePhysicalLimit) {
        if (kind != SHMDeviceMappingStreamingDirect) {
            return OS_EOK;
        }
        TRACE("__DecideTranslatedBounce: buffer %u offset %zu, length %zu %s, and the request allows no bounce",
              SHMBufferGetID(buffer), offset, length, SHMDeviceBounceReasonName(reason));
        return OS_ENOENT;
    }

    // The caller asked for the original pages only, and they cannot be used.
    // This is an expected answer, and ScDmaMapShm logs it when it is an error.
    TRACE("__DecideTranslatedBounce: buffer %u offset %zu, length %zu %s, and mapping kind %u cannot bounce",
          SHMBufferGetID(buffer), offset, length, SHMDeviceBounceReasonName(reason), (unsigned int)kind);
    return OS_ENOTSUPPORTED;
}

/**
 * @brief Decide from the buffer's own pages whether bounce storage is required.
 *
 * Translated and direct contexts have different rules, see
 * __DecideTranslatedBounce and __DecideDirectBounce.
 */
static oserr_t
__DecideBounceUse(
    _In_     struct SHMBuffer*                buffer,
    _In_     struct SHMDeviceContext*         context,
    _In_     size_t                           offset,
    _In_     size_t                           length,
    _In_     enum DMADirection                direction,
    _In_     enum SHMDeviceMappingKind        kind,
    _In_Opt_ const struct DMAMapRequirements* requirements,
    _InOut_  struct __MappingLayout*          layout)
{
    uint64_t granularity = DMAAddressSpaceGetGranularity(context->AddressSpace);

    if (granularity != 0) {
        return __DecideTranslatedBounce(
            buffer,
            context,
            offset,
            length,
            direction,
            kind,
            granularity,
            layout
        );
    }

    return __DecideDirectBounce(
        buffer,
        context,
        offset,
        length,
        direction,
        kind,
        requirements,
        layout
    );
}

static oserr_t
__PrepareAddressMapping(
    _In_     struct SHMDeviceContext*         context,
    _In_     enum DMADirection                direction,
    _In_Opt_ const struct DMAMapRequirements* requirements,
    _InOut_  struct __MappingLayout*          layout)
{
    return DMAAddressMappingPrepare(
        context->AddressSpace,
        layout->Extents,
        layout->ExtentCount,
        context->AddressLimit,
        direction,
        requirements,
        &layout->AddressMapping
    );
}

/**
 * @brief Prepare the device addresses of translated bounce storage.
 *
 * The address mapping covers whole granules, so it is longer than the
 * request. LengthAlignment was already checked against the request, which is
 * the length the driver programs, so it is left out here. The padded length is
 * a whole number of granules and needs no such check. AddressAlignment still
 * applies, to the IOVA of the span.
 */
static oserr_t
__PrepareBounceAddressMapping(
    _In_     struct SHMDeviceContext*         context,
    _In_     enum DMADirection                direction,
    _In_Opt_ const struct DMAMapRequirements* requirements,
    _InOut_  struct __MappingLayout*          layout)
{
    struct DMAMapRequirements padded = { 0 };

    if (requirements != NULL) {
        padded.AddressAlignment = requirements->AddressAlignment;
    }
    return __PrepareAddressMapping(context, direction, &padded, layout);
}

/**
 * @brief Build the one device segment a translated bounce mapping publishes.
 *
 * The address mapping is one IOVA span over whole granules. The segment
 * starts at the payload inside that span and is exactly as long as the
 * request, so the driver never programs the padding. The segment is checked
 * against the span and against the caller's requirements before use.
 *
 * @return OS_EOK, or OS_ENOTSUPPORTED if the segment does not fit the span or
 *         does not meet the requirements.
 */
static oserr_t
__BuildPayloadSegment(
    _In_     size_t                           length,
    _In_Opt_ const struct DMAMapRequirements* requirements,
    _InOut_  struct __MappingLayout*          layout)
{
    const struct DMASegment* span;
    uint32_t                 count;
    size_t                   offset = __SHMDeviceBouncePayloadOffset(&layout->Bounce);
    uint64_t                 addressAlignment = requirements != NULL ? requirements->AddressAlignment : 0;
    uint64_t                 lengthAlignment = requirements != NULL ? requirements->LengthAlignment : 0;

    span = DMAAddressMappingSegments(layout->AddressMapping, &count);
    if (count != 1 || offset > span->Length || length > span->Length - offset) {
        ERROR("__BuildPayloadSegment: payload at %zu, length %zu does not fit %u segments",
              offset, length, count);
        return OS_ENOTSUPPORTED;
    }

    layout->PayloadSegment.Address = span->Address + offset;
    layout->PayloadSegment.Length = length;
    if ((addressAlignment != 0 && (layout->PayloadSegment.Address & (addressAlignment - 1)) != 0) ||
        (lengthAlignment != 0 && (layout->PayloadSegment.Length & (lengthAlignment - 1)) != 0)) {
        ERROR("__BuildPayloadSegment: payload %llx, length %zu breaks alignment %llu/%llu",
              (unsigned long long)layout->PayloadSegment.Address, length,
              (unsigned long long)addressAlignment, (unsigned long long)lengthAlignment);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

/**
 * @brief Prepare translated bounce storage for a mapping and its device
 *        addresses.
 */
static oserr_t
__PrepareTranslatedBounce(
    _In_     struct SHMBuffer*                buffer,
    _In_     struct SHMDeviceContext*         context,
    _In_     size_t                           offset,
    _In_     size_t                           length,
    _In_     enum DMADirection                direction,
    _In_Opt_ const struct DMAMapRequirements* requirements,
    _InOut_  struct __MappingLayout*          layout)
{
    oserr_t status;

    status = SHMDeviceBouncePrepareTranslated(
        buffer,
        context,
        offset,
        length,
        GetMemorySpacePageSize(),
        &layout->BouncePlan,
        &layout->Bounce,
        &layout->Extents,
        &layout->ExtentCount
    );
    if (status != OS_EOK) {
        return status;
    }

    // The address mapping logs its own failures.
    status = __PrepareBounceAddressMapping(context, direction, requirements, layout);
    if (status != OS_EOK) {
        return status;
    }
    return __BuildPayloadSegment(length, requirements, layout);
}

/**
 * @brief Build the device addresses for the layout, using bounce storage if
 *        needed.
 *
 * A translated mapping that bounces was planned by __DecideBounceUse, before
 * anything was allocated, and is prepared here directly. Otherwise the
 * buffer's own pages are tried first. A SHMDeviceMappingStreamingBounce
 * mapping in a direct context falls back to bounce pages when the device
 * cannot address those pages or their segments break its limits. A
 * translated context never falls back: once the original pages were chosen,
 * a failure such as IOVA exhaustion is returned as it is. After a fallback,
 * Extents is replaced by the extents of the bounce pages.
 */
static oserr_t
__BuildLayout(
    _In_     struct SHMBuffer*                buffer,
    _In_     struct SHMDeviceContext*         context,
    _In_     size_t                           offset,
    _In_     size_t                           length,
    _In_     enum DMADirection                direction,
    _In_     enum SHMDeviceMappingKind        kind,
    _In_Opt_ const struct DMAMapRequirements* requirements,
    _InOut_  struct __MappingLayout*          layout)
{
    uint64_t granularity = DMAAddressSpaceGetGranularity(context->AddressSpace);
    oserr_t  status;

    if (layout->BounceReason != SHMDeviceBounceReasonNone && granularity != 0) {
        return __PrepareTranslatedBounce(
            buffer,
            context,
            offset,
            length,
            direction,
            requirements,
            layout
        );
    }

    if (layout->BounceReason == SHMDeviceBounceReasonNone) {
        // Check the physical ranges and build the list of segments as the
        // device sees them.
        status = __PrepareAddressMapping(context, direction, requirements, layout);
        if (status == OS_EOK) {
            return OS_EOK;
        }

        if (granularity != 0 || kind != SHMDeviceMappingStreamingBounce ||
            (status != OS_ENOENT && status != OS_ENOTSUPPORTED)) {
            return status;
        }
        TRACE("__BuildLayout: context %p falls back to bounce pages: %u", context, status);
        layout->BounceReason = status == OS_ENOENT ?
            SHMDeviceBounceReasonUnreachable : SHMDeviceBounceReasonBreaksAlignment;
    }

    status = SHMDeviceBouncePrepareDirect(
        buffer,
        context,
        offset,
        length,
        GetMemorySpacePageSize(),
        requirements,
        &layout->Bounce,
        &layout->Extents,
        &layout->ExtentCount
    );
    if (status != OS_EOK) {
        return status;
    }

    // The address mapping logs its own failures.
    return __PrepareAddressMapping(context, direction, requirements, layout);
}

/**
 * @brief Release the layout of a mapping that failed before it was installed.
 *
 * Installing has not happened, so the device never saw this layout. Releasing
 * a prepared address mapping should never fail. If it does, log it and stop,
 * because the bounce pages and the extent list must not be freed while
 * something may still point at them.
 *
 * The bounce storage is released next. Its kernel views and pool calls cannot
 * fail in a healthy kernel. If one does, the units that could not be freed are
 * quarantined. They stay out of the pool for good, so no later pool user can
 * share pages with a view that may still exist, and they keep counting in the
 * context's held bytes. Their record array is not freed either. The layout goes
 * away with this call, so nothing refers to them afterwards. The pages are lost
 * on purpose and can never be handed out again. No device ever had a
 * translation to them, so nothing has to be stopped, the binding stays open and
 * the context stays usable.
 *
 * @param originalStatus The error that caused the release. Only used for logging.
 */
static void
__ReleaseLayout(
    _In_    SHMDeviceContext_t*     context,
    _InOut_ struct __MappingLayout* layout,
    _In_    oserr_t                 originalStatus)
{
    oserr_t status;

    if (layout->AddressMapping != NULL) {
        status = DMAAddressMappingRelease(&layout->AddressMapping);
        if (status != OS_EOK) {
            // Everything behind the address mapping stays allocated: the
            // bounce storage keeps counting in the held bytes, and the views
            // and the extent list are left as they are.
            ERROR("SHMDeviceMappingPrepare: context %p prepared address release failed, bounce storage and extents are kept: %u (original status %u)",
                  context, status, originalStatus);
            assert(status == OS_EOK);
            return;
        }
    }

    status = SHMDeviceBounceRelease(context, &layout->Bounce);
    if (status != OS_EOK) {
        ERROR("SHMDeviceMappingPrepare: context %p bounce release failed, %zu bytes left allocated: %u (original status %u)",
              context, SHMDeviceBounceBytesAllocated(&layout->Bounce), status, originalStatus);
    }

    if (layout->Extents != NULL) {
        kfree(layout->Extents);
        layout->Extents = NULL;
    }
}

/**
 * @brief Fill in a prepared mapping and hand the layout over to it.
 *
 * The whole mapping is filled in before __MapBuffer links it, because a cancel
 * can find it once it is linked. The references to the source buffer and the
 * context stay valid through installation and any cleanup after a hardware
 * stop. Nobody may use the mapping until __MapBuffer marks it Ready.
 */
static void
__FillMapping(
    _InOut_ struct SHMDeviceMapping*      mapping,
    _In_    struct SHMBuffer*             buffer,
    _In_    struct SHMDeviceContext*      context,
    _In_    size_t                        offset,
    _In_    size_t                        length,
    _In_    enum DMADirection             direction,
    _In_    enum SHMDeviceMappingKind     kind,
    _In_    const struct __MappingLayout* layout)
{
    SHMAccessInitialize(&mapping->Access, buffer, offset, length);
    mapping->Context = context;
    mapping->Offset = offset;
    mapping->Length = length;
    mapping->CpuCache = layout->Bounce.Mode != SHMDeviceBounceNone ?
        layout->Bounce.CpuCache : SHMBufferGetCachePolicy(buffer);
    mapping->Kind = kind;
    mapping->State = SHMDeviceMappingPreparing;

    if (__SHMDeviceMappingIsStreaming(mapping)) {
        mapping->Stream = (SHMDeviceStream_t) {
            .Bounce = layout->Bounce,
            .PayloadSegment = layout->PayloadSegment
        };
    } else {
        mapping->Persistent.Uses = 0;
    }

    mapping->Direction = direction;
    mapping->Extents = layout->Extents;
    mapping->ExtentCount = layout->ExtentCount;
    mapping->AddressMapping = layout->AddressMapping;
}

/**
 * @brief Prepare and check a buffer range. The device cannot use it yet.
 *
 * The caller, __MapBuffer, already holds the buffer and context references
 * this needs. This function records the physical extents that cache syncs use
 * later and builds the device addresses. A direct context may switch to bounce
 * pages when the device cannot reach the original pages or their layout breaks
 * the device's limits. A translated context (one behind an IOMMU) uses the
 * original pages only when they are whole granules that match the range
 * exactly. They are never rounded up. Otherwise a streaming mapping that
 * allows bounce copies the range through private storage of whole granules,
 * chosen from the original pages before anything is allocated.
 *
 * All allocation and layout work happens here, before any device address is
 * installed. A direct mapping may try again with bounce pages, so installing
 * runs once, on the layout that was finally chosen.
 */
oserr_t
SHMDeviceMappingPrepare(
    _In_     struct SHMBuffer*             buffer,
    _In_     SHMDeviceContext_t*           context,
    _In_     const SHMDeviceMapRequest_t*  request,
    _In_Opt_ const struct DMARequirements* allocationRequirements,
    _Out_    SHMDeviceMapping_t**          mappingOut)
{
    struct SHMDeviceMapping* mapping = NULL;
    struct __MappingLayout   layout = { 0 };
    oserr_t                  status;

    status = SHMBufferGatherExtents(
        buffer,
        request->Offset,
        request->Length,
        &layout.Extents,
        &layout.ExtentCount
    );
    if (status != OS_EOK) {
        return status;
    }

    status = __DecideBounceUse(
        buffer,
        context,
        request->Offset,
        request->Length,
        request->Direction,
        request->Kind,
        request->Requirements,
        &layout
    );
    if (status != OS_EOK) {
        goto cleanup;
    }

    mapping = kmalloc(sizeof(struct SHMDeviceMapping));
    if (mapping == NULL) {
        ERROR("SHMDeviceMappingPrepare: failed to allocate a mapping for buffer %u", SHMBufferGetID(buffer));
        status = OS_EOOM;
        goto cleanup;
    }

    memset(mapping, 0, sizeof(struct SHMDeviceMapping));
    atomic_init(&mapping->Lifetime.References, 1);

    status = __BuildLayout(
        buffer,
        context,
        request->Offset,
        request->Length,
        request->Direction,
        request->Kind,
        request->Requirements,
        &layout
    );
    if (status != OS_EOK) {
        goto cleanup;
    }

    if (allocationRequirements != NULL) {
        status = __CheckRequirements(layout.AddressMapping, allocationRequirements);
        if (status != OS_EOK) {
            goto cleanup;
        }
    }

    __FillMapping(
        mapping,
        buffer,
        context,
        request->Offset,
        request->Length,
        request->Direction,
        request->Kind,
        &layout
    );
    if (request->Kind == SHMDeviceMappingRegions) {
        // Look up the registered regions covering this range, verify each
        // region's segments meet alignment rules, and set up fault tracking.
        status = SHMDeviceRegionsPrepare(mapping, request->Requirements);
        if (status != OS_EOK) {
            goto cleanup;
        }
    }

    SHMDeviceBounceReportPrepared(context, request->Length, layout.BounceReason, &layout.Bounce);

    *mappingOut = mapping;
    return OS_EOK;

cleanup:
    __ReleaseLayout(context, &layout, status);
    if (mapping != NULL) {
        kfree(mapping);
    }
    return status;
}
