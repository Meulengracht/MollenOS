/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_V3D_H__
#define __GRAPHICS_V3D_H__

#include <graphics/v3d_hardware.h>

// Version of the graphics_v3d contract that this library implements.
#define GRAPHICS_V3D_VERSION 1U

// Service features in GraphicsV3dInfo.Features. They tell what the service can
// do, apart from what the GPU can do. Bits 1 to 8 answer the
// DRM_V3D_PARAM_SUPPORTS_* question named next to it. Bit 9 is no DRM
// parameter: it tells that submit_cl takes GRAPHICS_V3D_FLAG_SESSION_JOB.
#define GRAPHICS_V3D_FEATURE_COMMAND_LISTS        UINT64_C(0x1)   // submit_cl
#define GRAPHICS_V3D_FEATURE_TEXTURE_FORMATTING   UINT64_C(0x2)   // SUPPORTS_TFU
#define GRAPHICS_V3D_FEATURE_COMPUTE              UINT64_C(0x4)   // SUPPORTS_CSD
#define GRAPHICS_V3D_FEATURE_CACHE_FLUSH          UINT64_C(0x8)   // SUPPORTS_CACHE_FLUSH
#define GRAPHICS_V3D_FEATURE_PERFORMANCE_COUNTERS UINT64_C(0x10)  // SUPPORTS_PERFMON
#define GRAPHICS_V3D_FEATURE_MULTIPLE_SYNCS       UINT64_C(0x20)  // SUPPORTS_MULTISYNC_EXT
#define GRAPHICS_V3D_FEATURE_CPU_JOBS             UINT64_C(0x40)  // SUPPORTS_CPU_QUEUE
#define GRAPHICS_V3D_FEATURE_SUPER_PAGES          UINT64_C(0x80)  // SUPPORTS_SUPER_PAGES
#define GRAPHICS_V3D_FEATURE_RESET_COUNTERS       UINT64_C(0x100) // GLOBAL/CONTEXT_RESET_COUNTER
#define GRAPHICS_V3D_FEATURE_SESSION_JOBS         UINT64_C(0x200) // GRAPHICS_V3D_FLAG_SESSION_JOB

// The features this version implements: command list jobs, in both forms.
// describe_gpu reports GRAPHICS_V3D_FEATURE_SESSION_JOBS only when the
// hardware can run session jobs (see enum GraphicsV3dJobForms).
#define GRAPHICS_V3D_FEATURES (GRAPHICS_V3D_FEATURE_COMMAND_LISTS | GRAPHICS_V3D_FEATURE_SESSION_JOBS)

// Flags of GraphicsV3dCommandList.
// The job is a session job (see enum GraphicsJobForm). It names no accesses.
#define GRAPHICS_V3D_FLAG_SESSION_JOB UINT32_C(0x1)

/**
 * Answer of GraphicsV3dDescribe.
 * Identity: The identity registers, as the GPU reported them.
 * Features: GRAPHICS_V3D_FEATURE_* bits of what the service implements.
 */
struct GraphicsV3dInfo {
    struct GraphicsV3dIdentity Identity;
    uint64_t                   Features;
};

/**
 * A GPU address, named by the mapping that holds it and the offset into it.
 * All zero means the position is not there.
 */
struct GraphicsV3dPosition {
    struct GraphicsObjectRef Mapping;
    uint64_t                 Offset;
};

/**
 * A command list. The GPU reads commands from Start until it reaches End, and
 * follows the branches in the list on the way. Mesa branches into a new
 * buffer when a list grows, so Start and End may name different mappings.
 * Start: The first command.
 * End: The first byte after the last command, in the mapping that holds the
 *      last command. So Offset is at least 1.
 * Both are all zero when the job has no such list.
 */
struct GraphicsV3dList {
    struct GraphicsV3dPosition Start;
    struct GraphicsV3dPosition End;
};

/**
 * A byte range inside a GPU mapping.
 * Mapping: A mapping reference of the session.
 * Offset: First byte of the range, counted from the start of the mapping.
 * Length: Number of bytes. Zero means the range is not there, and then Mapping
 *         and Offset must be zero too.
 */
struct GraphicsV3dRange {
    struct GraphicsObjectRef Mapping;
    uint64_t                 Offset;
    uint64_t                 Length;
};

/**
 * The command part of a command list job. See GraphicsV3dHardwareJob for the
 * rules each field must follow.
 * Binning: The binning command list (bcl_start to bcl_end). May be absent.
 * Rendering: The render command list (rcl_start to rcl_end).
 * TileAllocation: Memory the binner fills with tile lists (qma, qms).
 * TileState: The tile state array the binner writes (qts, and its size).
 * Flags: GRAPHICS_V3D_FLAG_SESSION_JOB or zero. No other bit is defined.
 */
struct GraphicsV3dCommandList {
    struct GraphicsV3dList  Binning;
    struct GraphicsV3dList  Rendering;
    struct GraphicsV3dRange TileAllocation;
    struct GraphicsV3dRange TileState;
    uint32_t                Flags;
};

/**
 * One command list submission. The arrays are read only during the call.
 * RequestId: Follows the common job rules for request IDs and retries.
 * Context: The context the job runs in.
 * Accesses: Every GPU mapping the job uses, with a common access mode. Each
 *           entry must name a mapping, not a buffer. At least 1, and at most
 *           MaxJobAccesses. Empty for a session job, which uses every live
 *           mapping of the session.
 * BinningDependencies: Completions to wait for before binning (in_sync_bcl).
 * RenderingDependencies: Completions to wait for before rendering (in_sync_rcl).
 *                        Together the two lists hold at most
 *                        MaxJobDependencies entries.
 * Commands: The command lists, the tile ranges and the flags.
 */
struct GraphicsV3dSubmission {
    uint64_t                        RequestId;
    struct GraphicsObjectRef        Context;
    const struct GraphicsJobAccess* Accesses;
    uint32_t                        AccessCount;
    const struct GraphicsObjectRef* BinningDependencies;
    uint32_t                        BinningDependencyCount;
    const struct GraphicsObjectRef* RenderingDependencies;
    uint32_t                        RenderingDependencyCount;
    struct GraphicsV3dCommandList   Commands;
};

struct GraphicsV3d;

/**
 * @brief Create the V3D extension for one GPU and read its identity.
 * @param hardware Hardware callbacks and device. Copied.
 * @param extensionOut Receives the extension. Unchanged on failure.
 * @return OS_EOK, OS_EINVALPARAMS for a missing callback or an unknown job
 *         form, OS_EOOM, or the error of ReadIdentity (logged).
 */
oserr_t
GraphicsV3dCreate(
    _In_    const struct GraphicsV3dHardware* hardware,
    _Out_   struct GraphicsV3d**              extensionOut);

/**
 * @brief Free the extension. Call GraphicsV3dProtocolDetach first, so no
 *        request can reach it any more. Jobs that were already accepted do
 *        not use the extension.
 * @param extension Extension from GraphicsV3dCreate, or NULL.
 */
void
GraphicsV3dDestroy(
    _In_    struct GraphicsV3d* extension);

/**
 * @brief Tell a client which GPU it has and what the service does with it.
 * @param service Serialized core.
 * @param extension The V3D extension of that core.
 * @param caller Authenticated caller.
 * @param session Session of the caller. It may be closing.
 * @param infoOut Receives the identity and the service features on OS_EOK.
 *                The features are GRAPHICS_V3D_FEATURES, without
 *                GRAPHICS_V3D_FEATURE_SESSION_JOBS when the hardware runs
 *                list jobs only.
 * @return OS_EOK, or the session lookup error.
 */
oserr_t
GraphicsV3dDescribe(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsV3d*        extension,
    _In_    const struct GraphicsCaller*     caller,
    _In_    const struct GraphicsSessionRef* session,
    _Out_   struct GraphicsV3dInfo*          infoOut);

/**
 * @brief Check a command list job and submit it as one job of the common core.
 * The flow is:
 * 1. Authenticate the session.
 * 2. Check the request without looking anything up: the flags, the lists,
 *    and each list and range against the access list. A session job on
 *    hardware that runs list jobs only is refused first. For a session job the
 *    access list must be empty instead, and each list and range must name a
 *    mapping. Those mappings, each once, become the job's named mappings,
 *    which the core resolves for Prepare.
 * 3. Join the two dependency lists, binning first, into the job's one list.
 * 4. Write the retry key and hand the job to GraphicsJobSubmit. The core
 *    replays a retry, resolves the references, and then calls Prepare. Prepare
 *    checks each list and range against the size and the GPU address of its
 *    mapping, and passes the GPU addresses to the hardware.
 * @param service Serialized core whose job callbacks are those of the hardware.
 * @param extension The V3D extension of that core.
 * @param caller Authenticated caller.
 * @param session Active session.
 * @param submission The job.
 * @param completionOut Receives the completion on OS_EOK. Unchanged on error.
 * @return OS_EOK when accepted, a session error, OS_EINVALPARAMS when a rule
 *         of steps 2 or 4 is broken, also for the session job flag on
 *         hardware that runs list jobs only, or any error of
 *         GraphicsJobSubmit. An
 *         identical retry returns the same completion without a second
 *         Prepare, and a changed retry OS_EPROTOCOL. A retry that breaks a rule
 *         of step 2 gets OS_EINVALPARAMS instead. A rejected job leaves nothing
 *         behind and uses no request ID.
 */
oserr_t
GraphicsV3dSubmit(
    _In_    struct GraphicsService*             service,
    _In_    const struct GraphicsV3d*           extension,
    _In_    const struct GraphicsCaller*        caller,
    _In_    const struct GraphicsSessionRef*    session,
    _In_    const struct GraphicsV3dSubmission* submission,
    _Out_   struct GraphicsObjectRef*           completionOut);

#endif
