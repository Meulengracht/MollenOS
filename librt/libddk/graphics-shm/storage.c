/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "private.h"
#include <os/grants.h>
#include <os/memory.h>
#include <os/syslog.h>
#include <stdlib.h>

/**
 * @brief Round a buffer size up to whole pages.
 * @return OS_EOK, or OS_EINVALPARAMS when the rounded size does not fit size_t
 *         or the 32-bit length of a grant token.
 */
static oserr_t
__StorageCapacity(
    _In_    uint64_t size,
    _Out_   size_t*  capacityOut)
{
    size_t pageSize = MemoryPageSize();
    size_t pages;

    if (!size || size > SIZE_MAX - (pageSize - 1)) {
        return OS_EINVALPARAMS;
    }
    pages = ((size_t)size + (pageSize - 1)) / pageSize;
    if (pages > UINT32_MAX / pageSize) {
        return OS_EINVALPARAMS;
    }
    *capacityOut = pages * pageSize;
    return OS_EOK;
}

oserr_t
GraphicsShmBufferAllocate(
    _In_  uint64_t                  size,
    _Out_ struct GraphicsShmBuffer** bufferOut)
{
    struct GraphicsShmBuffer* buffer;
    size_t                    capacity;
    oserr_t                   status;

    status = __StorageCapacity(size, &capacity);
    if (status != OS_EOK) {
        return status;
    }
    // calloc leaves the access session without a handle, so it opens on the
    // first Begin.
    buffer = calloc(1, sizeof(*buffer));
    if (buffer == NULL) {
        return OS_EOOM;
    }
    buffer->Size = (size_t)size;
    buffer->Capacity = capacity;
    buffer->State = GraphicsShmBufferIdle;
    *bufferOut = buffer;
    return OS_EOK;
}

/**
 * @brief The Create callback of plain SHM storage, for backends without a
 *        DMA context. The storage gets the CPU cache policy of ordinary
 *        memory. See GraphicsShmDeviceStorageCreate for the other kind.
 */
static oserr_t
__Create(
    _In_    void*    device,
    _In_    uint64_t size,
    _Out_   void**   storageOut)
{
    struct GraphicsShmBuffer* buffer;
    // No SHM_PRIVATE, so the storage can be shared through a grant token. No
    // key either: a key would also be a global name for the storage.
    SHM_t parameters = {
        .Key = NULL,
        .Flags = SHM_COMMIT | SHM_CLEAN,
        .Access = SHM_ACCESS_READ | SHM_ACCESS_WRITE
    };
    oserr_t status;

    (void)device;
    status = GraphicsShmBufferAllocate(size, &buffer);
    if (status != OS_EOK) {
        return status;
    }
    parameters.Size = buffer->Capacity;
    status = SHMCreate(&parameters, &buffer->Handle);
    if (status != OS_EOK) {
        free(buffer);
        return status;
    }
    // SHMCreate supplies the mapping and zeroes committed pages, also the
    // bytes after Size. Nothing after this can fail.
    *storageOut = buffer;
    return OS_EOK;
}

static oserr_t
__BeginCpu(
    _In_    void*                device,
    _InOut_ void*                storage,
    _In_    uint64_t             offset,
    _In_    size_t               length,
    _In_    enum GraphicsCpuMode mode,
    _Out_   void**               addressOut)
{
    struct GraphicsShmBuffer* buffer = storage;
    enum SHMCpuAccess         access;
    oserr_t                   status;

    (void)device;
    (void)length;
    if (buffer->State != GraphicsShmBufferIdle) {
        return OS_EBUSY;
    }
    if (buffer->Access.Handle == UUID_INVALID) {
        // The caller has checked the byte range: the typed extension in
        // Prepare for jobs, GraphicsBufferBeginCpu for the service's own
        // copies. The core lets only one CPU interval or job step use a
        // buffer at a time, so one session over the whole buffer covers every
        // Begin. Opening it once also avoids an allocation for each copy.
        status = SHMAccessOpen(&buffer->Handle, 0, buffer->Size, &buffer->Access);
        if (status != OS_EOK) {
            return status;
        }
    }
    // A client view of this storage has its own kernel session. The kernel
    // returns OS_EBUSY here while that session holds conflicting access.
    access = mode == GraphicsCpuRead ? SHMCpuAccessRead : SHMCpuAccessWrite;
    status = SHMAccessBeginCpu(&buffer->Access, access, SHMWaitNonBlocking, NULL);
    if (status != OS_EOK) {
        return status;
    }
    buffer->State = GraphicsShmBufferActive;
    *addressOut = (uint8_t*)SHMBuffer(&buffer->Handle) + (size_t)offset;
    return OS_EOK;
}

static oserr_t
__EndCpu(
    _In_    void* device,
    _InOut_ void* storage)
{
    struct GraphicsShmBuffer* buffer = storage;
    oserr_t                   status;

    (void)device;
    status = SHMAccessEndCpu(&buffer->Access);
    if (status != OS_EOK) {
        // The buffer stays Active. Neither destruction nor another Begin may
        // treat this interval as stopped until the kernel confirms it.
        return status;
    }
    buffer->State = GraphicsShmBufferIdle;
    return OS_EOK;
}

static oserr_t
__Destroy(
    _In_    void* device,
    _InOut_ void* storage)
{
    struct GraphicsShmBuffer* buffer = storage;
    oserr_t                   status;

    (void)device;
    if (buffer->State == GraphicsShmBufferActive) {
        return OS_EBUSY;
    }
    buffer->State = GraphicsShmBufferClosing;
    status = SHMAccessClose(&buffer->Access);
    if (status != OS_EOK) {
        return status;
    }
    // Close the kernel access session before releasing its attachment. On a
    // partial release failure keep the same payload and never query its mapping.
    status = SHMRelease(&buffer->Handle);
    if (status != OS_EOK) {
        return status;
    }
    free(buffer);
    return OS_EOK;
}

/**
 * @brief Create a grant token for the whole storage, bound to one receiver.
 * The token is reusable, so the client can attach it more than once until it
 * is revoked. Its receiver must be a security group ID, which is 32 bits wide.
 * @return OS_EOK, OS_EPERMISSIONS for a receiver that is not a group ID, or
 *         the error from OSGrantTokenCreate.
 */
static oserr_t
__ExportClientView(
    _In_    void*                         device,
    _InOut_ void*                         storage,
    _In_    enum GraphicsClientViewAccess access,
    _In_    uint64_t                      receiver,
    _Out_   GrantToken_t*                 tokenOut)
{
    struct GraphicsShmBuffer* buffer = storage;
    GrantTokenOptions_t       options = { 0 };
    GrantToken_t              token;
    oserr_t                   status;

    (void)device;
    if (receiver == UUID_INVALID || receiver > UINT32_MAX) {
        return OS_EPERMISSIONS;
    }
    options.ResourceType = GrantTokenResourceTypeSHM;
    options.TargetType = GrantTokenTargetTypeSpecific;
    options.TargetGlobalHandleID = (uuid_t)receiver;
    options.Scope = GrantTokenScopeRead;
    if (access == GraphicsClientViewReadWrite) {
        options.Scope = GrantTokenScopeRead | GrantTokenScopeWrite;
    }
    options.Data.SHM.Offset = 0;
    options.Data.SHM.Length = (uint32_t)buffer->Capacity;
    options.Flags = 0;

    // OSGrantTokenCreate may write part of the token before it fails. Only a
    // token from a successful call reaches the core.
    status = OSGrantTokenCreate(buffer->Handle.ID, &options, &token);
    if (status != OS_EOK) {
        return status;
    }
    *tokenOut = token;
    return OS_EOK;
}

static oserr_t
__RevokeClientView(
    _In_    void*               device,
    _InOut_ void*               storage,
    _In_    const GrantToken_t* token)
{
    (void)device;
    (void)storage;
    return OSGrantTokenRevoke(token->ControlHandleID);
}

/**
 * @brief Attach and map the storage of another process from a grant token.
 * The record is the same as for storage this library creates, so every
 * other callback works on it. Destroy releases the attachment, which leaves
 * the other process's storage alone. The token must cover whole pages: CPU
 * mappings and device mappings cover whole pages, and a page partly outside
 * the token could not be mapped at all. The service maps the storage for
 * reading and writing, as it does with its own, so it can begin CPU access
 * and the device can be mapped in both directions. The core has checked the
 * resource type and the length against its limits.
 * @return OS_EOK, OS_EINVALPARAMS for an offset or a length that is not whole
 *         pages, OS_EPERMISSIONS for a token without read and write access,
 *         OS_EOOM, or the error of SHMAttachToken or SHMMap.
 */
static oserr_t
__Import(
    _In_    void*               device,
    _In_    const GrantToken_t* token,
    _Out_   void**              storageOut)
{
    struct GraphicsShmBuffer* buffer;
    size_t                    pageSize = MemoryPageSize();
    unsigned int              scope = GrantTokenScopeRead | GrantTokenScopeWrite;
    oserr_t                   status;
    oserr_t                   undo;

    (void)device;
    if ((token->Options.Data.SHM.Offset % pageSize) != 0 || (token->Options.Data.SHM.Length % pageSize) != 0) {
        return OS_EINVALPARAMS;
    }
    if (((unsigned int)token->Options.Scope & scope) != scope) {
        return OS_EPERMISSIONS;
    }
    status = GraphicsShmBufferAllocate(token->Options.Data.SHM.Length, &buffer);
    if (status != OS_EOK) {
        return status;
    }

    // Offsets of a token attachment count from the start of the token, so
    // the mapping starts at zero and covers the whole token.
    status = SHMAttachToken(token, &buffer->Handle);
    if (status != OS_EOK) {
        ERROR("graphics-shm: attaching the token of export %u failed (%u)",
              (uint32_t)token->ExportGlobalHandleID, status);
        free(buffer);
        return status;
    }
    status = SHMMap(&buffer->Handle, 0, buffer->Capacity, SHM_ACCESS_READ | SHM_ACCESS_WRITE);
    if (status != OS_EOK) {
        ERROR("graphics-shm: mapping %zu bytes of the token of export %u failed (%u)",
              buffer->Capacity, (uint32_t)token->ExportGlobalHandleID, status);
        undo = SHMRelease(&buffer->Handle);
        if (undo != OS_EOK) {
            // The attachment stays until the process ends. Nothing refers to
            // it any more, so it holds the pages and nothing else.
            ERROR("graphics-shm: releasing the attachment of export %u after a failed map failed (%u)",
                  (uint32_t)token->ExportGlobalHandleID, undo);
        }
        free(buffer);
        return status;
    }
    *storageOut = buffer;
    return OS_EOK;
}

static const struct GraphicsClientViewOps g_shmClientViews = {
    .Export = __ExportClientView,
    .Revoke = __RevokeClientView
};

static const struct GraphicsStorageOps g_shmStorage = {
    .Create = __Create,
    .Destroy = __Destroy,
    .BeginCpu = __BeginCpu,
    .EndCpu = __EndCpu,
    .ClientViews = &g_shmClientViews,
    // Plain SHM has the cache policy of ordinary memory. A device that does
    // not see the CPU cache gets its bytes only through the cache work of a
    // device use, which waits for the client's CPU access to end. So the
    // client's views need the access calls.
    .ClientViewAccessCalls = GraphicsClientViewAccessCallsNeeded,
    .Import = __Import
};

const struct GraphicsStorageOps*
GraphicsShmStorageOperations(void)
{
    return &g_shmStorage;
}

const OSHandle_t*
GraphicsShmStorageHandle(
    _In_    const void* storage)
{
    const struct GraphicsShmBuffer* buffer = storage;

    return &buffer->Handle;
}
