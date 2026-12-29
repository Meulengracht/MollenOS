/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * Bind and Unbind: the GPU memory callbacks of the core. Also the Create
 * callback of buffer storage.
 *
 * Buffer storage is the SHM storage of graphics-shm, created through the
 * backend's DMA context (GraphicsShmDeviceStorageCreate). The GPU does not
 * see the CPU cache on the Raspberry Pi boards, so the kernel makes every CPU
 * mapping of the storage uncached. The device uses that a job begins and ends
 * (queue.c) then do no cache work, and a session job needs none for the
 * buffers it does not name. GraphicsV3dStorageSetUp therefore sets the job
 * forms the backend offers together with the storage, and states that a
 * client's views of the storage need no CPU access calls (feature bit 3 of
 * the device description).
 *
 * Bind maps the buffer's SHM storage for the device, takes a run of GPU
 * addresses, writes one page table entry for each 4 KiB page and asks for an
 * MMU flush. A job that uses the mapping waits for that flush before the GPU
 * starts it.
 *
 * Unbind clears the entries and asks for a flush. It answers OS_EBUSY until
 * that flush has finished. Only then does it unmap the storage and free the
 * addresses, so the GPU can never reach pages the kernel took back through an
 * old TLB entry.
 *
 * The mapping records come from a pool made at creation, so neither callback
 * allocates.
 */
#include "private.h"
#include <ddk/graphics/shm_storage.h>
#include <os/syslog.h>
#include <stdlib.h>

oserr_t
GraphicsV3dMemoryCreate(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ uint32_t                   mappingCount)
{
    uint32_t i;

    backend->Mappings = calloc(mappingCount, sizeof(*backend->Mappings));
    if (backend->Mappings == NULL) {
        return OS_EOOM;
    }
    backend->MappingCount = mappingCount;
    for (i = mappingCount; i > 0; i--) {
        backend->Mappings[i - 1].NextFree = backend->FreeMappings;
        backend->FreeMappings = &backend->Mappings[i - 1];
    }
    return OS_EOK;
}

static void
__ReleaseRecord(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ struct GraphicsV3dMapping* mapping)
{
    mapping->State = GraphicsV3dMappingFree;
    mapping->Dma = NULL;
    mapping->NextFree = backend->FreeMappings;
    backend->FreeMappings = mapping;
    backend->LiveMappings--;
}

/**
 * @brief Enter a mapped buffer into the page table at a new run of GPU
 *        addresses.
 * @return OS_EOK, OS_EOOM when no run of addresses is free, or
 *         OS_EINVALPARAMS when the segments do not fit page table entries.
 */
static oserr_t
__Enter(
    _In_ struct GraphicsV3dBackend* backend,
    _In_ struct GraphicsV3dMapping* mapping,
    _In_ uint64_t                   bytes)
{
    const struct DMASegment* segments;
    uint32_t                 segmentCount = 0;
    uint32_t                 granules;
    oserr_t                  status;

    granules = (uint32_t)((bytes + GRAPHICS_V3D_GRANULE_BYTES - 1) / GRAPHICS_V3D_GRANULE_BYTES);
    status = GraphicsV3dAddressTake(&backend->Addresses, granules, &mapping->FirstGranule);
    if (status != OS_EOK) {
        ERROR("graphics-v3d-hardware: no free GPU addresses for %llu bytes", (unsigned long long)bytes);
        return status;
    }
    segments = DMAMappingSegments(mapping->Dma, &segmentCount);
    status = GraphicsV3dMmuEnter(backend, mapping->FirstGranule, segments, segmentCount, bytes);
    if (status != OS_EOK) {
        ERROR("graphics-v3d-hardware: the device addresses of a buffer do not fit the page table");
        GraphicsV3dAddressFree(&backend->Addresses, mapping->FirstGranule, granules);
        return status;
    }
    mapping->GranuleCount = granules;
    mapping->Pages = (uint32_t)(bytes / V3D_PAGE_SIZE);
    return OS_EOK;
}

static oserr_t
__Bind(
    _In_    void*     device,
    _InOut_ void*     storage,
    _In_    uint64_t  length,
    _Out_   uint64_t* addressOut,
    _Out_   void**    mappingOut)
{
    struct GraphicsV3dBackend* backend = device;
    struct GraphicsV3dMapping* mapping = backend->FreeMappings;
    // The device segments must be whole pages, because each page table entry
    // maps one page.
    struct DMAMapRequirements  requirements = {
        .AddressAlignment = V3D_PAGE_SIZE,
        .LengthAlignment = V3D_PAGE_SIZE
    };
    uint64_t                   bytes;
    oserr_t                    status;
    oserr_t                    undo;

    if (length == 0 || length > GRAPHICS_MAX_BUFFER_BYTES) {
        return OS_EINVALPARAMS;
    }
    if (mapping == NULL) {
        // The pool holds one record for each buffer of each session.
        ERROR("graphics-v3d-hardware: no free mapping record");
        return OS_EBUSY;
    }

    // The SHM storage is whole CPU pages, which are whole GPU pages too, so
    // the rounded length stays inside the storage.
    bytes = (length + V3D_PAGE_SIZE - 1) & ~(uint64_t)(V3D_PAGE_SIZE - 1);
    status = DMAMapSHMPersistent(
        backend->Dma,
        GraphicsShmStorageHandle(storage),
        0,
        (size_t)bytes,
        DMABidirectional,
        &requirements,
        &mapping->Dma
    );
    if (status != OS_EOK) {
        ERROR("graphics-v3d-hardware: mapping a buffer for the device failed (%i)", (int)status);
        mapping->Dma = NULL;
        return status;
    }
    status = __Enter(backend, mapping, bytes);
    if (status != OS_EOK) {
        undo = DMAUnmap(&mapping->Dma);
        if (undo != OS_EOK) {
            // Nothing entered the page table, so the GPU cannot reach the
            // pages. The kernel keeps the DMA mapping until the process
            // ends. The record stays in the pool.
            ERROR("graphics-v3d-hardware: unmapping a buffer after a failed bind failed (%i)", (int)undo);
            mapping->Dma = NULL;
        }
        return status;
    }

    backend->FreeMappings = mapping->NextFree;
    backend->LiveMappings++;
    mapping->State = GraphicsV3dMappingBound;
    mapping->FlushTicket = GraphicsV3dFlushRequest(backend);
    GraphicsV3dAdvance(backend, GRAPHICS_V3D_TIME_UNKNOWN, GraphicsV3dPowerCycleNotAllowed);
    *addressOut = (uint64_t)mapping->FirstGranule * GRAPHICS_V3D_GRANULE_BYTES;
    *mappingOut = mapping;
    return OS_EOK;
}

static oserr_t
__Unbind(
    _In_    void* device,
    _InOut_ void* storage,
    _InOut_ void* mapping)
{
    struct GraphicsV3dBackend* backend = device;
    struct GraphicsV3dMapping* record = mapping;
    oserr_t                    status;

    (void)storage;
    if (record->State == GraphicsV3dMappingBound) {
        GraphicsV3dMmuClear(backend, record->FirstGranule, record->Pages);
        record->FlushTicket = GraphicsV3dFlushRequest(backend);
        record->State = GraphicsV3dMappingUnbinding;
    }
    if (record->State != GraphicsV3dMappingUnbinding) {
        ERROR("graphics-v3d-hardware: unbind of a mapping that is not bound");
        return OS_EINVALPARAMS;
    }

    // The flush often finishes inside this call.
    GraphicsV3dAdvance(backend, GRAPHICS_V3D_TIME_UNKNOWN, GraphicsV3dPowerCycleNotAllowed);
    if (!GraphicsV3dFlushDone(backend, record->FlushTicket)) {
        return OS_EBUSY;
    }
    status = DMAUnmap(&record->Dma);
    if (status != OS_EOK) {
        ERROR("graphics-v3d-hardware: unmapping a buffer failed (%i)", (int)status);
        return status;
    }
    GraphicsV3dAddressFree(&backend->Addresses, record->FirstGranule, record->GranuleCount);
    __ReleaseRecord(backend, record);
    return OS_EOK;
}

const struct GraphicsMemoryOps g_graphicsV3dMemory = {
    .Bind = __Bind,
    .Unbind = __Unbind
};

/**
 * @brief The Create callback of buffer storage. The storage comes from the
 *        GPU's own DMA context, so it has the CPU cache policy of the GPU.
 */
static oserr_t
__CreateStorage(
    _In_  void*    device,
    _In_  uint64_t size,
    _Out_ void**   storageOut)
{
    struct GraphicsV3dBackend* backend = device;
    oserr_t                    status;

    status = GraphicsShmDeviceStorageCreate(backend->Dma, size, storageOut);
    if (status != OS_EOK) {
        ERROR("graphics-v3d-hardware: creating the storage of a buffer of %llu bytes failed (%i)",
            (unsigned long long)size, (int)status);
        return status;
    }
    return OS_EOK;
}

void
GraphicsV3dStorageSetUp(
    _In_ struct GraphicsV3dBackend* backend)
{
    // Only the creation needs the device. Destroy, CPU access, client views
    // and the import of another process's storage (Import) work the same on
    // every SHM storage, so they stay those of the library. Bind maps the
    // storage for the GPU before any job uses it, imported storage included,
    // and the core destroys the storage only after Unbind has unmapped it.
    backend->Storage = *GraphicsShmStorageOperations();
    backend->Storage.Create = __CreateStorage;

    // A session job names only the mappings of its lists and tile ranges, so
    // the device uses of a job (queue.c) cover only those. The GPU may still
    // reach every other mapping of the session, and nothing does cache work
    // for those. That is safe only because Create above makes every buffer
    // through the GPU's DMA context: each CPU mapping of it is uncached when
    // the GPU does not see the CPU cache, as on the Raspberry Pi, and cached
    // only when the GPU does. So the job forms are set here, next to the
    // storage, and storage of another kind must not offer session jobs.
    // Imported storage has the cache policy its owner gave it, which the
    // service cannot see. graphics.gr therefore tells clients to import only
    // storage that needs no cache work, such as display images. On the
    // Raspberry Pi 4 they come from the device pool, which is uncached. On
    // the Raspberry Pi 5 they get the policy of the scaler's DMA context,
    // uncached when the scaler does not see the CPU cache. That has not been
    // checked on a board yet.
    backend->Forms = GraphicsV3dListAndSessionJobs;

    // For the same reason a client's view of this storage needs no cache
    // work, so it needs no CPU access calls either: the core reports
    // feature bit 3 of the device description from this value. The order
    // between a client and the GPU is then the client's business, as for
    // session jobs. Plain SHM storage keeps the value Needed.
    backend->Storage.ClientViewAccessCalls = GraphicsClientViewAccessCallsNotNeeded;
}
