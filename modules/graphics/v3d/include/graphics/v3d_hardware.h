/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_V3D_HARDWARE_H__
#define __GRAPHICS_V3D_HARDWARE_H__

#include <ddk/graphics/job.h>

/**
 * Identity registers of a V3D GPU, as the GPU reports them. The library passes
 * them on unchanged, and the client decodes them itself. Each one answers the
 * DRM_V3D_PARAM_V3D_* question of the same name in Mesa's v3d_drm.h.
 * UifConfig: V3D_UIFCFG.
 * HubIdent1, HubIdent2, HubIdent3: V3D_HUB_IDENT1 to V3D_HUB_IDENT3.
 * Core0Ident0, Core0Ident1, Core0Ident2: V3D_CORE0_IDENT0 to V3D_CORE0_IDENT2.
 */
struct GraphicsV3dIdentity {
    uint32_t UifConfig;
    uint32_t HubIdent1;
    uint32_t HubIdent2;
    uint32_t HubIdent3;
    uint32_t Core0Ident0;
    uint32_t Core0Ident1;
    uint32_t Core0Ident2;
};

/**
 * A command list as the GPU sees it. The GPU reads commands from Start until
 * it reaches End, and follows the branches in the list on the way, so Start
 * and End may lie in different mappings.
 * Start: GPU address of the first command.
 * End: GPU address of the first byte after the last command.
 * Both are zero when the job has no such list.
 */
struct GraphicsV3dGpuList {
    uint32_t Start;
    uint32_t End;
};

/**
 * A byte range as the GPU sees it.
 * Address: First GPU address of the range.
 * Length: Number of bytes. Address + Length never passes 0xFFFFFFFF. Both are
 *         zero when the job has no such range.
 */
struct GraphicsV3dGpuRange {
    uint32_t Address;
    uint32_t Length;
};

/**
 * A command list job after every check the library makes. These are the
 * values a backend writes into the V3D registers:
 * Binning: CT0CA and CT0EA. Zero when the job has no binning list.
 * Rendering: CT1CA and CT1EA.
 * TileAllocation: QMA and QMS, the memory the binner fills with tile lists.
 * TileState: QTS, the tile state array the binner writes. Length is the size
 *            the client gave, the register takes only the address.
 *
 * The library has checked that:
 * - The rendering list is there. The tile allocation and the tile state are
 *   there exactly when the binning list is.
 * - The first and the last byte of each list, and each tile range, lie inside
 *   GPU mappings that the job names as accesses. For a session job they lie
 *   inside live mappings of the session.
 * - The access mode allows what the GPU does there: Read or Write for the
 *   command lists, Write for the tile ranges. A session job counts as a
 *   writer of every mapping it uses.
 * - Every address and every end fits in 32 bits.
 *
 * The library does not read the command lists. Addresses inside them, such as
 * branches, shader records and textures, are not checked here. Only the GPU
 * page tables of the backend can keep the GPU inside the job's mappings.
 */
struct GraphicsV3dHardwareJob {
    struct GraphicsV3dGpuList  Binning;
    struct GraphicsV3dGpuList  Rendering;
    struct GraphicsV3dGpuRange TileAllocation;
    struct GraphicsV3dGpuRange TileState;
};

/**
 * The hardware interface of the V3D library. A hardware backend supplies it.
 * Both callbacks run on the serialized executor of the core. They must not
 * call back into the core or wait for another request on that executor.
 *
 * ReadIdentity is called once, by GraphicsV3dCreate. It reads the identity
 * registers and returns their values as the GPU reports them. It may touch
 * hardware, so the GPU must be powered when the extension is created. Failure
 * leaves identityOut unchanged.
 *
 * PrepareCommandList is called during admission of a job, after every check
 * of the library passed. resources holds the backend context and the job's
 * accesses, in the client's order, and job holds the checked GPU addresses.
 * For a session job, resources holds instead the mappings that the lists and
 * the tile ranges name, each once, in the order binning start, binning end,
 * rendering start, rendering end, tile allocation, tile state, all with mode
 * Write. The job may reach every other live mapping of the session too. Both
 * are valid only during the call, so the backend copies what it needs. It
 * builds its own job record and returns it in preparedOut. It must not start
 * the job or touch the GPU or the storage. On failure it releases its partial
 * work and leaves preparedOut unchanged. The job may still be rejected after
 * a successful call. The core then calls GraphicsJobOps.Destroy on it.
 *
 * The prepared job then runs through the backend's GraphicsJobOps (Start,
 * Poll, Destroy) like every other job, so the module must give the core the
 * job callbacks of the same backend.
 */
struct GraphicsV3dHardwareOps {
    oserr_t (*ReadIdentity)(
        _In_    void*                       device,
        _Out_   struct GraphicsV3dIdentity* identityOut);
    oserr_t (*PrepareCommandList)(
        _In_    void*                                device,
        _In_    const struct GraphicsJobResources*   resources,
        _In_    const struct GraphicsV3dHardwareJob* job,
        _Out_   void**                               preparedOut);
};

/**
 * Which job forms (see enum GraphicsJobForm) the hardware can run.
 * ListJobsOnly: Only list jobs. The extension then clears feature bit 9 in
 *               describe_gpu and refuses the session job flag. This is the
 *               value of a zeroed structure, because it is always safe: a
 *               list job names every buffer, so the backend can do the DMA
 *               and cache work for each one.
 * ListAndSessionJobs: Both forms. A session job names no buffers, so nothing
 *                     can do cache work for each buffer it uses. Hardware
 *                     may offer session jobs only when no buffer needs such
 *                     work: the GPU sees the CPU cache, or every CPU mapping
 *                     of a GPU buffer is uncached. The V3D of the Raspberry
 *                     Pi 4 and 5 does not see the CPU cache, and its backend
 *                     offers both forms because it makes every buffer
 *                     uncached for the CPU (modules/graphics/v3d/hardware,
 *                     memory.c).
 */
enum GraphicsV3dJobForms {
    GraphicsV3dListJobsOnly = 0,
    GraphicsV3dListAndSessionJobs
};

/**
 * The hardware a V3D extension drives.
 * Ops: The hardware callbacks. Both must be set.
 * Device: The backend's device state, passed to every callback. A module
 *         normally gives the same pointer as GraphicsBackend.Device. Kept
 *         valid until the extension is destroyed.
 * Forms: The job forms the hardware can run. It is a fact of the hardware,
 *        fixed for the life of the extension, so it is a value here and not
 *        a callback.
 */
struct GraphicsV3dHardware {
    const struct GraphicsV3dHardwareOps* Ops;
    void*                                Device;
    enum GraphicsV3dJobForms             Forms;
};

#endif
