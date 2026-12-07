/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_V3D_PRIVATE_H__
#define __GRAPHICS_V3D_PRIVATE_H__

#include <graphics/v3d.h>

// Bytes of the canonical encoding of a command list in the retry key: four
// list positions of 24 bytes, two tile ranges of 32 bytes, the number of
// binning dependencies and the flags.
#define GRAPHICS_V3D_KEY_BYTES 168U

/**
 * The extension of one GPU.
 * Hardware: The hardware callbacks and device given at creation.
 * Identity: The identity registers, read once at creation.
 */
struct GraphicsV3d {
    struct GraphicsV3dHardware Hardware;
    struct GraphicsV3dIdentity Identity;
};

/**
 * The places of a command list job that the GPU is pointed at. Each one is a
 * byte region of a mapping. A command list gives two regions: its first byte
 * and its last byte. The bytes in between may lie in other mappings, because
 * the list may branch.
 */
enum GraphicsV3dRegion {
    GraphicsV3dBinningStart,
    GraphicsV3dBinningEnd,
    GraphicsV3dRenderingStart,
    GraphicsV3dRenderingEnd,
    GraphicsV3dTileAllocationRegion,
    GraphicsV3dTileStateRegion,
    GraphicsV3dRegionCount
};

/**
 * For each region of a checked command list, the position of the access that
 * covers it, indexed by enum GraphicsV3dRegion. In a session job it is the
 * position among the named mappings. Entries of regions that are not there
 * are not used.
 */
struct GraphicsV3dRegionAccesses {
    uint32_t Index[GraphicsV3dRegionCount];
};

/**
 * @brief Check the command list of a list job against the job's access list.
 *        Nothing is looked up, so this runs before admission.
 * The rules:
 * - Flags is zero.
 * - A list is there when both its positions are, and absent when both are
 *   all zero. The rendering list must be there.
 * - End names the mapping of the last command, so its Offset is at least 1.
 *   In the mapping of Start, End lies after Start.
 * - The tile allocation and the tile state are there exactly when the
 *   binning list is. An absent range is all zero.
 * - Each region names a mapping that an access of the job names too, with a
 *   mode that allows the GPU's use. The GPU reads the command lists, so they
 *   need Read or Write. Overwrite is refused, because an overwrite ignores a
 *   failed earlier writer, and the GPU would then run commands that were
 *   lost. The GPU writes the tile ranges, so they need Write. Read cannot
 *   write, and Overwrite promises that the job replaces every byte of the
 *   buffer, which the service cannot check for these ranges.
 * @param commands The command list.
 * @param accesses The job's accesses, as the client gave them.
 * @param accessCount Number of accesses.
 * @param regionAccessesOut Receives which access covers each region.
 * @return OS_EOK, or OS_EINVALPARAMS when a rule is broken.
 */
oserr_t
GraphicsV3dCheckCommandList(
    _In_    const struct GraphicsV3dCommandList* commands,
    _In_    const struct GraphicsJobAccess*      accesses,
    _In_    uint32_t                             accessCount,
    _Out_   struct GraphicsV3dRegionAccesses*    regionAccessesOut);

/**
 * @brief Check the command list of a session job and list the mappings it
 *        names. Nothing is looked up, so this runs before admission. The core
 *        then checks that each named mapping is live.
 * The rules:
 * - Flags is GRAPHICS_V3D_FLAG_SESSION_JOB and nothing else.
 * - The same rules for which lists and ranges are there, and for the
 *   positions of a list, as GraphicsV3dCheckCommandList.
 * - Each region names a mapping. A session job counts as a writer of every
 *   mapping it uses, so every use is allowed. The core checks that each named
 *   reference is a live mapping.
 * @param commands The command list.
 * @param mappingsOut Room for GraphicsV3dRegionCount entries. Receives each
 *                    named mapping once, in region order, with mode Write.
 * @param mappingCountOut Receives the number of named mappings.
 * @param regionAccessesOut Receives which named mapping covers each region.
 * @return OS_EOK, or OS_EINVALPARAMS when a rule is broken.
 */
oserr_t
GraphicsV3dNameRegionMappings(
    _In_    const struct GraphicsV3dCommandList* commands,
    _Out_   struct GraphicsJobAccess*            mappingsOut,
    _Out_   uint32_t*                            mappingCountOut,
    _Out_   struct GraphicsV3dRegionAccesses*    regionAccessesOut);

/**
 * @brief Turn a checked command list into GPU addresses, once the core has
 *        resolved the accesses. Runs in Prepare.
 * The rules:
 * - Each region lies inside the mapping of its access.
 * - Each region ends at or below 0xFFFFFFFF, because V3D takes 32-bit GPU
 *   addresses, and the end of a command list is the first address after it.
 * @param commands A command list that passed GraphicsV3dCheckCommandList.
 * @param regionAccesses Its result, or that of GraphicsV3dNameRegionMappings.
 * @param resources The resolved accesses, in the client's order, or the
 *                  resolved named mappings of a session job.
 * @param jobOut Receives the GPU addresses. Absent lists and ranges are zero.
 * @return OS_EOK, or OS_EINVALPARAMS when a rule is broken.
 */
oserr_t
GraphicsV3dResolveCommandList(
    _In_    const struct GraphicsV3dCommandList*    commands,
    _In_    const struct GraphicsV3dRegionAccesses* regionAccesses,
    _In_    const struct GraphicsJobResources*      resources,
    _Out_   struct GraphicsV3dHardwareJob*          jobOut);

/**
 * @brief Write the retry key of a command list job.
 * The core already compares the context, the accesses and the joined
 * dependency list. The key covers the rest: every field of the two lists and
 * the two tile ranges, how many of the joined dependencies came from the
 * binning list, and the flags. Values are written in little-endian byte
 * order, and every byte after them is zero.
 * @param commands The command list.
 * @param binningDependencyCount Number of binning dependencies.
 * @param key Receives GRAPHICS_JOB_KEY_BYTES bytes.
 */
void
GraphicsV3dWriteKey(
    _In_    const struct GraphicsV3dCommandList* commands,
    _In_    uint32_t                             binningDependencyCount,
    _Out_   uint8_t*                             key);

#endif
