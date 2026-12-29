/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_EXECUTION_H__
#define __GRAPHICS_EXECUTION_H__

#include <ddk/graphics/types.h>
#include <os/types/grants.h>

/**
 * Client client view callbacks let a client map the storage of a buffer into its own address
 * space. They are optional, and only storage that the kernel can share between
 * processes can supply them. The token covers the whole storage. This can be
 * more than the buffer size, because CPU mappings always cover whole pages.
 *
 * Export creates a grant token for the storage. Only the security group given
 * by receiver may attach the token, and only with the given access. Success
 * fills tokenOut. Failure creates nothing and leaves tokenOut unchanged.
 *
 * Revoke receives the token from Export. Success means that no new attachment
 * of the token is possible. Attachments and mappings that the client already
 * made stay valid. The kernel keeps the pages until the client lets go of them.
 * Failure keeps the token valid, and the core calls Revoke again later. The
 * core keeps the storage alive until Revoke succeeds.
 *
 * Neither callback starts or ends CPU access. The client opens its own kernel
 * CPU access sessions on its own attachment, and the kernel keeps those apart
 * from the sessions that BeginCpu opens.
 */
struct GraphicsClientViewOps {
    oserr_t (*Export)(
        _In_    void*                         device,
        _InOut_ void*                         storage,
        _In_    enum GraphicsClientViewAccess access,
        _In_    uint64_t                      receiver,
        _Out_   GrantToken_t*                 tokenOut);
    oserr_t (*Revoke)(
        _In_    void*               device,
        _InOut_ void*               storage,
        _In_    const GrantToken_t* token);
};

/**
 * Whether a client must use CPU access calls on its client view of the
 * storage (SHMAccessBeginCpu and SHMAccessEndCpu around every read and
 * write). The storage table states it in ClientViewAccessCalls, and the core
 * reports feature bit 3 (GRAPHICS_FEATURE_CLIENT_VIEWS_ANY_TIME) from it.
 *
 * Needed: The rules of client views without bit 3. The client opens CPU
 *         access around every access, and a job that needs the bytes waits
 *         until the client ends it. Zero, so a table that states nothing
 *         keeps these rules.
 * NotNeeded: The client reads and writes through its view at any time,
 *         without access calls and without waiting for jobs for the sake of
 *         the CPU cache. Only storage that needs no cache work may state it:
 *         the device sees the CPU cache, or every CPU mapping of the storage
 *         is uncached. The order between the client and a job is then the
 *         client's own business, as for session jobs (graphics_v3d.gr).
 */
enum GraphicsClientViewAccessCalls {
    GraphicsClientViewAccessCallsNeeded = 0,
    GraphicsClientViewAccessCallsNotNeeded
};

/**
 * Storage callbacks manage the storage of buffers. Create returns zeroed storage with
 * no partial allocation on error. Destroy failure keeps storage valid for retry.
 * BeginCpu is nonblocking and starts no access on failure. Success returns a
 * local pointer covering the requested range until the first EndCpu attempt.
 * EndCpu success proves CPU access ended; failure keeps the access session and
 * storage valid for retry. It must never repeat the caller's memory operation.
 * The core excludes jobs while CPU access is active or its end is unresolved.
 * No CPU pointer, physical address or writable fence storage crosses IPC.
 *
 * BeginCpu returns OS_EBUSY when other CPU access to the storage conflicts,
 * for example a client that holds CPU access through its own client view. Jobs treat
 * this as "try again on later progress", see GraphicsJobOps.
 *
 * ClientViews is optional. Leave it NULL for storage that cannot be shared. Without
 * it the core answers client view requests with OS_ENOTSUPPORTED.
 *
 * ClientViewAccessCalls tells clients whether their views need CPU access
 * calls, see enum GraphicsClientViewAccessCalls. It matters only together with
 * ClientViews.
 *
 * Import is optional. It attaches storage that another process made and
 * shared through a grant token, such as a display image, and returns a
 * storage object that every other callback of the table accepts, Bind of the
 * memory callbacks included. Destroy lets go of the attachment, and the
 * other process keeps its storage. The core has checked that the token is an
 * SHM token with a length from 1 to MaxBufferBytes. Import checks what only
 * the storage knows, such as whole pages, and leaves nothing behind on
 * failure. Success fills storageOut with the storage object. The buffer's
 * size is the token length. The storage is not zeroed: it holds what the
 * other process wrote. Without Import the
 * core answers import requests with OS_ENOTSUPPORTED and reports no feature
 * bit 5 (GRAPHICS_FEATURE_IMPORT).
 */
struct GraphicsStorageOps {
    oserr_t (*Create)(
        _In_    void*    device,
        _In_    uint64_t size,
        _Out_   void**   storageOut);
    oserr_t (*Destroy)(
        _In_    void* device,
        _InOut_ void* storage);
    oserr_t (*BeginCpu)(
        _In_    void*                device,
        _InOut_ void*                storage,
        _In_    uint64_t             offset,
        _In_    size_t               length,
        _In_    enum GraphicsCpuMode mode,
        _Out_   void**               addressOut);
    oserr_t (*EndCpu)(
        _In_    void* device,
        _InOut_ void* storage);
    const struct GraphicsClientViewOps* ClientViews;
    enum GraphicsClientViewAccessCalls  ClientViewAccessCalls;
    oserr_t (*Import)(
        _In_    void*               device,
        _In_    const GrantToken_t* token,
        _Out_   void**              storageOut);
};

/**
 * Memory callbacks bind one buffer into the device's GPU address space. They
 * are optional. Without them the backend has no mappings, and the core answers
 * every mapping request with OS_ENOTSUPPORTED. The callbacks receive validated
 * local objects, never wire structures.
 *
 * Bind receives the backend's own storage object (as returned by
 * GraphicsStorageOps.Create) and the number of bytes to map. The backend picks
 * the GPU address. A hardware backend finds the pages the device can reach from
 * its own storage object, for example through the DMA mapping it keeps there.
 * On success Bind returns a nonzero address and a pointer to the backend's state
 * for this mapping. The address stays fixed, and the backend must not give any
 * part of it to another mapping until Unbind of this mapping has succeeded. On
 * failure Bind undoes its partial work and leaves both outputs unchanged.
 *
 * Unbind removes the mapping from the GPU address space. The core calls it only
 * when no accepted job uses the mapping. Failure keeps the mapping bound, and
 * the core calls Unbind again later with the same arguments. The core keeps the
 * storage alive until Unbind succeeds.
 *
 * Neither callback starts or ends CPU access, and neither one copies data.
 */
struct GraphicsMemoryOps {
    oserr_t (*Bind)(
        _In_    void*     device,
        _InOut_ void*     storage,
        _In_    uint64_t  length,
        _Out_   uint64_t* addressOut,
        _Out_   void**    mappingOut);
    oserr_t (*Unbind)(
        _In_    void* device,
        _InOut_ void* storage,
        _InOut_ void* mapping);
};

/**
 * A prepared hardware job is private to its backend. V3D/Adreno adapters build
 * different job records before common admission; no universal command payload
 * is needed. The common scheduler keeps all context/mapping references while a
 * job can still run and resolves dependencies first. A native backend must
 * bracket device use with DDK access transitions and must not report Poll
 * success until those transitions finish. The V3D hardware library
 * (modules/graphics/v3d/hardware) does this for each mapping a job names.
 *
 * Start success means execution may have begun, not completion. Failure must
 * guarantee that hardware cannot access the job. An uncertain start must instead
 * be reported as started and resolved through completion or recovery.
 * Poll returns OS_EINPROGRESS while hardware may use resources. OS_EOK means
 * access and storage/cache transitions have ended and resultOut contains the final job result. Other poll errors
 * establish no stop guarantee. Destroy is called only before Start or after a
 * confirmed stop and access/cache cleanup; it releases backend job state.
 *
 * A client with a client view of a buffer can hold kernel CPU access to it at any
 * time, also while a job that uses the buffer is accepted or running. When
 * BeginCpu returns OS_EBUSY for that reason, Poll returns OS_EINPROGRESS and
 * tries the same step again on a later call. The job neither fails nor runs.
 * Start has no way to answer "not yet". A backend must therefore not take
 * storage access in Start. The V3D hardware library only queues the job in
 * Start, and begins its device uses when the job reaches the head of its queue.
 *
 * A session job (see enum GraphicsJobForm) may use every mapped buffer of its
 * session. A hardware backend gets only the mappings the command points the
 * hardware at, and takes no kernel access step and does no CPU cache work for
 * the other buffers. Nothing does that cache work later either, so a backend
 * may offer session jobs only when no buffer needs it: the device sees the
 * CPU cache, or every CPU mapping of its buffers is uncached. The V3D
 * hardware library creates its buffer storage through the GPU's DMA context
 * for that reason, which makes it uncached on the Raspberry Pi. The client
 * keeps its own CPU access apart from the GPU: it waits for the job
 * before it reads what the job wrote, and writes nothing the job may read
 * while the job may run.
 */
struct GraphicsJobOps {
    oserr_t (*Start)(
        _In_    void* device,
        _InOut_ void* preparedJob);
    oserr_t (*Poll)(
        _In_    void*    device,
        _InOut_ void*    preparedJob,
        _Out_   oserr_t* resultOut);
    void (*Destroy)(
        _In_    void* device,
        _InOut_ void* preparedJob);
};

/**
 * Proposed hardware interface. Nothing registers or calls it yet.
 * Quiesce requires admission closed and no concurrent Start calls. Success is
 * proof that this device can no longer access any submitted storage. Failure
 * leaves resources protected for another attempt. This handles a live backend;
 * recovery after driver-process death still needs the external device manager.
 * The common layer fails affected jobs and finishes DMA/cache work after stop.
 */
struct GraphicsRecoveryOps {
    oserr_t (*Quiesce)(
        _InOut_ void* device);
};

#endif
