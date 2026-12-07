/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "private.h"
#include <string.h>

// The largest end address of a region. V3D registers take 32-bit GPU
// addresses, and the end of a command list is the first address after it.
#define GRAPHICS_V3D_ADDRESS_END UINT64_C(0xFFFFFFFF)

/** What the GPU does with the bytes of a region. */
enum __RegionUse {
    __RegionRead,
    __RegionWrite
};

/**
 * One place of the job in a mapping that the GPU reaches.
 * Mapping, Offset, Length: The bytes. Length is zero when the place is not
 *                          there.
 * Use: What the GPU does with the bytes.
 */
struct __Region {
    struct GraphicsObjectRef Mapping;
    uint64_t                 Offset;
    uint64_t                 Length;
    enum __RegionUse         Use;
};

static bool
__PositionPresent(
    _In_    const struct GraphicsV3dPosition* position)
{
    return !GraphicsObjectRefIsZero(&position->Mapping) || position->Offset != 0;
}

/** A list is there when its start is. __CheckList makes sure End is too. */
static bool
__ListPresent(
    _In_    const struct GraphicsV3dList* list)
{
    return __PositionPresent(&list->Start);
}

/**
 * @brief Check whether a list is there, and that its two positions agree.
 * @param required Whether the list must be there.
 * @return OS_EOK, or OS_EINVALPARAMS.
 */
static oserr_t
__CheckList(
    _In_    const struct GraphicsV3dList* list,
    _In_    bool                          required)
{
    bool startPresent = __PositionPresent(&list->Start);
    bool endPresent = __PositionPresent(&list->End);

    if (startPresent != endPresent) {
        return OS_EINVALPARAMS;
    }
    if (!startPresent) {
        return required ? OS_EINVALPARAMS : OS_EOK;
    }

    // End names the mapping that holds the last command, so the last command
    // is the byte before End.
    if (list->End.Offset == 0) {
        return OS_EINVALPARAMS;
    }
    if (GraphicsObjectRefEqual(&list->Start.Mapping, &list->End.Mapping) &&
        list->End.Offset <= list->Start.Offset) {
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

/**
 * @brief Check whether a tile range is there. Only the binner uses the tile
 *        ranges, so each one is there exactly when the binning list is.
 * @return OS_EOK, or OS_EINVALPARAMS.
 */
static oserr_t
__CheckTileRange(
    _In_    const struct GraphicsV3dRange* range,
    _In_    bool                           binning)
{
    if (binning) {
        return range->Length != 0 ? OS_EOK : OS_EINVALPARAMS;
    }
    if (range->Length != 0 || range->Offset != 0 || !GraphicsObjectRefIsZero(&range->Mapping)) {
        return OS_EINVALPARAMS;
    }
    return OS_EOK;
}

/**
 * @brief Check which lists and tile ranges are there, and that the positions
 *        of each list agree.
 * @return OS_EOK, or OS_EINVALPARAMS.
 */
static oserr_t
__CheckShape(
    _In_    const struct GraphicsV3dCommandList* commands)
{
    bool    binning = __ListPresent(&commands->Binning);
    oserr_t status;

    status = __CheckList(&commands->Binning, false);
    if (status != OS_EOK) {
        return status;
    }
    status = __CheckList(&commands->Rendering, true);
    if (status != OS_EOK) {
        return status;
    }
    status = __CheckTileRange(&commands->TileAllocation, binning);
    if (status != OS_EOK) {
        return status;
    }
    return __CheckTileRange(&commands->TileState, binning);
}

/** The first byte and the last byte of a list, or two empty regions. */
static void
__ListRegions(
    _In_    const struct GraphicsV3dList* list,
    _Out_   struct __Region*              startOut,
    _Out_   struct __Region*              endOut)
{
    memset(startOut, 0, sizeof(*startOut));
    memset(endOut, 0, sizeof(*endOut));
    if (!__ListPresent(list)) {
        return;
    }
    startOut->Mapping = list->Start.Mapping;
    startOut->Offset = list->Start.Offset;
    startOut->Length = 1;
    startOut->Use = __RegionRead;
    endOut->Mapping = list->End.Mapping;
    endOut->Offset = list->End.Offset - 1;
    endOut->Length = 1;
    endOut->Use = __RegionRead;
}

static void
__RangeRegion(
    _In_    const struct GraphicsV3dRange* range,
    _Out_   struct __Region*               regionOut)
{
    regionOut->Mapping = range->Mapping;
    regionOut->Offset = range->Offset;
    regionOut->Length = range->Length;
    regionOut->Use = __RegionWrite;
}

/**
 * @brief List the regions of a command list that passed __CheckShape.
 * @param regionsOut GraphicsV3dRegionCount entries, indexed by enum GraphicsV3dRegion.
 */
static void
__Regions(
    _In_    const struct GraphicsV3dCommandList* commands,
    _Out_   struct __Region*                     regionsOut)
{
    __ListRegions(
        &commands->Binning,
        &regionsOut[GraphicsV3dBinningStart],
        &regionsOut[GraphicsV3dBinningEnd]
    );
    __ListRegions(
        &commands->Rendering,
        &regionsOut[GraphicsV3dRenderingStart],
        &regionsOut[GraphicsV3dRenderingEnd]
    );
    __RangeRegion(&commands->TileAllocation, &regionsOut[GraphicsV3dTileAllocationRegion]);
    __RangeRegion(&commands->TileState, &regionsOut[GraphicsV3dTileStateRegion]);
}

static bool
__ModeAllows(
    _In_    enum GraphicsAccessMode mode,
    _In_    enum __RegionUse        use)
{
    if (use == __RegionRead) {
        return mode == GraphicsAccessRead || mode == GraphicsAccessWrite;
    }
    return mode == GraphicsAccessWrite;
}

/**
 * @brief Find an access that names the region's mapping with a mode that
 *        allows the use. Several accesses may name the same mapping. Any one
 *        that allows the use is enough.
 * @return OS_EOK with the position, or OS_EINVALPARAMS when there is none.
 */
static oserr_t
__FindAccess(
    _In_    const struct __Region*          region,
    _In_    const struct GraphicsJobAccess* accesses,
    _In_    uint32_t                        accessCount,
    _Out_   uint32_t*                       indexOut)
{
    uint32_t i;

    for (i = 0; i < accessCount; i++) {
        if (GraphicsObjectRefEqual(&accesses[i].Object, &region->Mapping) &&
            __ModeAllows(accesses[i].Mode, region->Use)) {
            *indexOut = i;
            return OS_EOK;
        }
    }
    return OS_EINVALPARAMS;
}

oserr_t
GraphicsV3dCheckCommandList(
    _In_    const struct GraphicsV3dCommandList* commands,
    _In_    const struct GraphicsJobAccess*      accesses,
    _In_    uint32_t                             accessCount,
    _Out_   struct GraphicsV3dRegionAccesses*    regionAccessesOut)
{
    struct __Region regions[GraphicsV3dRegionCount];
    uint32_t        i;
    oserr_t         status;

    // A list job has no flags. The only flag makes a session job.
    if (commands->Flags != 0) {
        return OS_EINVALPARAMS;
    }
    status = __CheckShape(commands);
    if (status != OS_EOK) {
        return status;
    }

    memset(regionAccessesOut, 0, sizeof(*regionAccessesOut));
    __Regions(commands, regions);
    for (i = 0; i < GraphicsV3dRegionCount; i++) {
        if (regions[i].Length == 0) {
            continue;
        }
        status = __FindAccess(&regions[i], accesses, accessCount, &regionAccessesOut->Index[i]);
        if (status != OS_EOK) {
            return status;
        }
    }
    return OS_EOK;
}

/**
 * @brief Find a mapping among those already named, or name it.
 * @return The position of the mapping among the named mappings.
 */
static uint32_t
__NameMapping(
    _In_    const struct GraphicsObjectRef* mapping,
    _InOut_ struct GraphicsJobAccess*       mappings,
    _InOut_ uint32_t*                       mappingCount)
{
    uint32_t i;

    for (i = 0; i < *mappingCount; i++) {
        if (GraphicsObjectRefEqual(&mappings[i].Object, mapping)) {
            return i;
        }
    }
    mappings[i].Object = *mapping;
    mappings[i].Mode = GraphicsAccessWrite;
    (*mappingCount)++;
    return i;
}

oserr_t
GraphicsV3dNameRegionMappings(
    _In_    const struct GraphicsV3dCommandList* commands,
    _Out_   struct GraphicsJobAccess*            mappingsOut,
    _Out_   uint32_t*                            mappingCountOut,
    _Out_   struct GraphicsV3dRegionAccesses*    regionAccessesOut)
{
    struct __Region regions[GraphicsV3dRegionCount];
    uint32_t        mappingCount = 0;
    uint32_t        i;
    oserr_t         status;

    if (commands->Flags != GRAPHICS_V3D_FLAG_SESSION_JOB) {
        return OS_EINVALPARAMS;
    }
    status = __CheckShape(commands);
    if (status != OS_EOK) {
        return status;
    }

    // There are at most GraphicsV3dRegionCount regions, so the named mappings
    // fit the caller's array. The core checks that each one is a mapping
    // reference and live, and checks the count against MaxJobAccesses.
    memset(regionAccessesOut, 0, sizeof(*regionAccessesOut));
    __Regions(commands, regions);
    for (i = 0; i < GraphicsV3dRegionCount; i++) {
        if (regions[i].Length == 0) {
            continue;
        }
        regionAccessesOut->Index[i] = __NameMapping(&regions[i].Mapping, mappingsOut, &mappingCount);
    }
    *mappingCountOut = mappingCount;
    return OS_EOK;
}

/**
 * @brief Find the GPU address of a region, once its access is resolved.
 * @param addressOut Receives the GPU address of the first byte.
 * @return OS_EOK, or OS_EINVALPARAMS when the region does not fit its
 *         mapping or ends above GRAPHICS_V3D_ADDRESS_END.
 */
static oserr_t
__ResolveRegion(
    _In_    const struct __Region*               region,
    _In_    const struct GraphicsResolvedAccess* access,
    _Out_   uint32_t*                            addressOut)
{
    // Every access is a mapping access, so Size is the mapping's length.
    if (!GraphicsBufferRangeValid(access->Size, region->Offset, region->Length)) {
        return OS_EINVALPARAMS;
    }

    // The region fits its mapping, so Offset + Length cannot wrap. Compare by
    // subtraction, so the GPU address cannot wrap either.
    if (access->GpuAddress > GRAPHICS_V3D_ADDRESS_END ||
        region->Offset + region->Length > GRAPHICS_V3D_ADDRESS_END - access->GpuAddress) {
        return OS_EINVALPARAMS;
    }
    *addressOut = (uint32_t)(access->GpuAddress + region->Offset);
    return OS_EOK;
}

oserr_t
GraphicsV3dResolveCommandList(
    _In_    const struct GraphicsV3dCommandList*    commands,
    _In_    const struct GraphicsV3dRegionAccesses* regionAccesses,
    _In_    const struct GraphicsJobResources*      resources,
    _Out_   struct GraphicsV3dHardwareJob*          jobOut)
{
    struct __Region regions[GraphicsV3dRegionCount];
    uint32_t        addresses[GraphicsV3dRegionCount] = { 0 };
    uint32_t        i;
    oserr_t         status;

    __Regions(commands, regions);
    for (i = 0; i < GraphicsV3dRegionCount; i++) {
        if (regions[i].Length == 0) {
            continue;
        }
        status = __ResolveRegion(
            &regions[i],
            &resources->Accesses[regionAccesses->Index[i]],
            &addresses[i]
        );
        if (status != OS_EOK) {
            return status;
        }
    }

    // The end of a list is the address after its last byte. The region check
    // above keeps that address at or below GRAPHICS_V3D_ADDRESS_END.
    memset(jobOut, 0, sizeof(*jobOut));
    if (__ListPresent(&commands->Binning)) {
        jobOut->Binning.Start = addresses[GraphicsV3dBinningStart];
        jobOut->Binning.End = addresses[GraphicsV3dBinningEnd] + 1;
    }
    jobOut->Rendering.Start = addresses[GraphicsV3dRenderingStart];
    jobOut->Rendering.End = addresses[GraphicsV3dRenderingEnd] + 1;
    jobOut->TileAllocation.Address = addresses[GraphicsV3dTileAllocationRegion];
    jobOut->TileAllocation.Length = (uint32_t)commands->TileAllocation.Length;
    jobOut->TileState.Address = addresses[GraphicsV3dTileStateRegion];
    jobOut->TileState.Length = (uint32_t)commands->TileState.Length;
    return OS_EOK;
}
