/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * Overflow memory of the binner. When the binner runs out of tile memory it
 * raises OUT_OF_MEMORY and stops until it gets more. The library then hands
 * it the next free chunk of GRAPHICS_V3D_OVERFLOW_CHUNK_BYTES. A chunk stays
 * with its job until the GPU has stopped the job, because the render part of
 * the same job reads what the binner wrote there.
 *
 * All chunks live in one SHM buffer that only the GPU uses. It is mapped for
 * the device and entered in the page table at bring-up, and one DMA use is
 * begun then and kept until teardown. So handing out a chunk takes two
 * register writes and nothing else. When every chunk is in use, the queue
 * resets the GPU and the job ends with OS_EOOM (see queue.c).
 */
#include "private.h"
#include <os/shm.h>
#include <os/syslog.h>

oserr_t
GraphicsV3dOverflowCreate(
    _In_ struct GraphicsV3dBackend* backend)
{
    struct GraphicsV3dOverflow* overflow = &backend->Overflow;
    // Ordinary committed SHM, like buffer storage. It is never shared.
    SHM_t                       parameters = {
        .Key = NULL,
        .Flags = SHM_COMMIT | SHM_CLEAN,
        .Access = SHM_ACCESS_READ | SHM_ACCESS_WRITE,
        .Size = (size_t)GRAPHICS_V3D_OVERFLOW_BYTES
    };
    struct DMAMapRequirements   requirements = {
        .AddressAlignment = V3D_PAGE_SIZE,
        .LengthAlignment = V3D_PAGE_SIZE
    };
    const struct DMASegment*    segments;
    uint32_t                    segmentCount = 0;
    oserr_t                     status;

    status = SHMCreate(&parameters, &overflow->Shm);
    if (status != OS_EOK) {
        ERROR("graphics-v3d-hardware: creating the overflow memory failed (%i)", (int)status);
        return status;
    }
    overflow->Stage = GraphicsV3dOverflowCreated;

    status = DMAMapSHMPersistent(
        backend->Dma,
        &overflow->Shm,
        0,
        (size_t)GRAPHICS_V3D_OVERFLOW_BYTES,
        DMABidirectional,
        &requirements,
        &overflow->Dma
    );
    if (status != OS_EOK) {
        ERROR("graphics-v3d-hardware: mapping the overflow memory failed (%i)", (int)status);
        return status;
    }
    overflow->Stage = GraphicsV3dOverflowMapped;

    status = GraphicsV3dAddressTake(
        &backend->Addresses,
        (uint32_t)(GRAPHICS_V3D_OVERFLOW_BYTES / GRAPHICS_V3D_GRANULE_BYTES),
        &overflow->FirstGranule
    );
    if (status != OS_EOK) {
        ERROR("graphics-v3d-hardware: no GPU addresses for the overflow memory");
        return status;
    }
    segments = DMAMappingSegments(overflow->Dma, &segmentCount);
    status = GraphicsV3dMmuEnter(backend, overflow->FirstGranule, segments, segmentCount,
        GRAPHICS_V3D_OVERFLOW_BYTES);
    if (status != OS_EOK) {
        ERROR("graphics-v3d-hardware: the overflow memory does not fit the page table");
        GraphicsV3dAddressFree(&backend->Addresses, overflow->FirstGranule,
            (uint32_t)(GRAPHICS_V3D_OVERFLOW_BYTES / GRAPHICS_V3D_GRANULE_BYTES));
        return status;
    }
    overflow->Pages = (uint32_t)(GRAPHICS_V3D_OVERFLOW_BYTES / V3D_PAGE_SIZE);
    overflow->Stage = GraphicsV3dOverflowEntered;

    // Only the GPU uses this memory, so the one use is kept for the life of
    // the backend. Nothing else can hold the storage, so the begin cannot
    // meet a conflict.
    status = DMABeginUse(overflow->Dma, &overflow->Use, SHMWaitNonBlocking, NULL);
    if (status != OS_EOK) {
        ERROR("graphics-v3d-hardware: starting the device use of the overflow memory failed (%i)", (int)status);
        return status;
    }
    overflow->Stage = GraphicsV3dOverflowInUse;
    overflow->FreeChunks = UINT64_MAX;
    return OS_EOK;
}

oserr_t
GraphicsV3dOverflowDestroy(
    _In_ struct GraphicsV3dBackend* backend)
{
    struct GraphicsV3dOverflow* overflow = &backend->Overflow;
    oserr_t                     status;

    // Each stage is undone once. A failure keeps the stage, so a later call
    // goes on from there.
    if (overflow->Stage == GraphicsV3dOverflowInUse) {
        status = DMAEndUse(&overflow->Use);
        if (status != OS_EOK) {
            ERROR("graphics-v3d-hardware: ending the device use of the overflow memory failed (%i)", (int)status);
            return status;
        }
        overflow->Stage = GraphicsV3dOverflowEntered;
    }
    if (overflow->Stage == GraphicsV3dOverflowEntered) {
        GraphicsV3dMmuClear(backend, overflow->FirstGranule, overflow->Pages);
        GraphicsV3dAddressFree(&backend->Addresses, overflow->FirstGranule,
            (uint32_t)(GRAPHICS_V3D_OVERFLOW_BYTES / GRAPHICS_V3D_GRANULE_BYTES));
        overflow->Stage = GraphicsV3dOverflowMapped;
    }
    if (overflow->Stage == GraphicsV3dOverflowMapped) {
        status = DMAUnmap(&overflow->Dma);
        if (status != OS_EOK) {
            ERROR("graphics-v3d-hardware: unmapping the overflow memory failed (%i)", (int)status);
            return status;
        }
        overflow->Stage = GraphicsV3dOverflowCreated;
    }
    if (overflow->Stage == GraphicsV3dOverflowCreated) {
        status = SHMRelease(&overflow->Shm);
        if (status != OS_EOK) {
            ERROR("graphics-v3d-hardware: releasing the overflow memory failed (%i)", (int)status);
            return status;
        }
        overflow->Stage = GraphicsV3dOverflowNone;
    }
    return OS_EOK;
}

oserr_t
GraphicsV3dOverflowGive(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ struct GraphicsV3dJob*     job)
{
    struct GraphicsV3dOverflow* overflow = &backend->Overflow;
    uint64_t                    address;
    uint32_t                    chunk;
    oserr_t                     status;

    if (overflow->FreeChunks == 0) {
        return OS_EOOM;
    }
    for (chunk = 0; (overflow->FreeChunks & (UINT64_C(1) << chunk)) == 0; chunk++) {
    }

    // The address first, then the size. Writing the size hands the memory
    // over and lets the binner go on.
    address = (uint64_t)overflow->FirstGranule * GRAPHICS_V3D_GRANULE_BYTES +
        (uint64_t)chunk * GRAPHICS_V3D_OVERFLOW_CHUNK_BYTES;
    status = GraphicsV3dWrite(backend, backend->Core, V3D_PTB_OVERFLOW_ADDRESS, (uint32_t)address);
    if (status != OS_EOK) {
        return status;
    }
    // The chunk belongs to the job from here on: the binner may have seen
    // the address.
    overflow->FreeChunks &= ~(UINT64_C(1) << chunk);
    job->Chunks |= UINT64_C(1) << chunk;
    return GraphicsV3dWrite(backend, backend->Core, V3D_PTB_OVERFLOW_SIZE, GRAPHICS_V3D_OVERFLOW_CHUNK_BYTES);
}

void
GraphicsV3dOverflowReturn(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ struct GraphicsV3dJob*     job)
{
    backend->Overflow.FreeChunks |= job->Chunks;
    job->Chunks = 0;
}
