/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include <graphics/shm_storage.h>
#include <os/grants.h>
#include <os/memory.h>
#include <os/shm.h>
#include <stdlib.h>

/**
 * Where the service's own use of one buffer's storage stands.
 * Idle: No CPU access of the service is active.
 * Active: The kernel granted CPU access, and End has not succeeded yet.
 * Closing: Destroy has started. SHMRelease may have partly unmapped the
 *          storage on failure, so only Destroy may run again.
 */
enum __GraphicsShmBufferState {
    __GraphicsShmBufferIdle,
    __GraphicsShmBufferActive,
    __GraphicsShmBufferClosing
};

/**
 * One buffer's SHM storage. The mapping and the access session have different
 * lifetimes. Ending CPU access never unmaps the bytes.
 * Handle: The service's attachment. It is mapped for the life of the buffer.
 * Access: The service's reusable kernel CPU access session, opened on first use.
 * Size: Size of the buffer in bytes, as given to Create.
 * Capacity: Size of the SHM storage, Size rounded up to whole pages. A client
 *           view token covers all of it, because CPU mappings cover whole
 *           pages.
 */
struct __GraphicsShmBuffer {
    OSHandle_t                    Handle;
    struct SHMAccessSession       Access;
    size_t                        Size;
    size_t                        Capacity;
    enum __GraphicsShmBufferState State;
};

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

static oserr_t
__Create(
    _In_    void*    device,
    _In_    uint64_t size,
    _Out_   void**   storageOut)
{
    struct __GraphicsShmBuffer* buffer;
    // No SHM_PRIVATE, so the storage can be shared through a grant token. No
    // key either: a key would also be a global name for the storage.
    SHM_t parameters = {
        .Key = NULL,
        .Flags = SHM_COMMIT | SHM_CLEAN,
        .Access = SHM_ACCESS_READ | SHM_ACCESS_WRITE
    };
    size_t  capacity;
    oserr_t status;

    (void)device;
    status = __StorageCapacity(size, &capacity);
    if (status != OS_EOK) {
        return status;
    }
    buffer = calloc(1, sizeof(*buffer));
    if (buffer == NULL) {
        return OS_EOOM;
    }
    parameters.Size = capacity;
    status = SHMCreate(&parameters, &buffer->Handle);
    if (status != OS_EOK) {
        free(buffer);
        return status;
    }
    // SHMCreate supplies the mapping and zeroes committed pages, also the
    // bytes after Size. Nothing after this can fail. The access session opens
    // on the first Begin.
    buffer->Size = (size_t)size;
    buffer->Capacity = capacity;
    buffer->State = __GraphicsShmBufferIdle;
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
    struct __GraphicsShmBuffer* buffer = storage;
    enum SHMCpuAccess           access;
    oserr_t                     status;

    (void)device;
    (void)length;
    if (buffer->State != __GraphicsShmBufferIdle) {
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
    buffer->State = __GraphicsShmBufferActive;
    *addressOut = (uint8_t*)SHMBuffer(&buffer->Handle) + (size_t)offset;
    return OS_EOK;
}

static oserr_t
__EndCpu(
    _In_    void* device,
    _InOut_ void* storage)
{
    struct __GraphicsShmBuffer* buffer = storage;
    oserr_t                     status;

    (void)device;
    status = SHMAccessEndCpu(&buffer->Access);
    if (status != OS_EOK) {
        // The buffer stays Active. Neither destruction nor another Begin may
        // treat this interval as stopped until the kernel confirms it.
        return status;
    }
    buffer->State = __GraphicsShmBufferIdle;
    return OS_EOK;
}

static oserr_t
__Destroy(
    _In_    void* device,
    _InOut_ void* storage)
{
    struct __GraphicsShmBuffer* buffer = storage;
    oserr_t                     status;

    (void)device;
    if (buffer->State == __GraphicsShmBufferActive) {
        return OS_EBUSY;
    }
    buffer->State = __GraphicsShmBufferClosing;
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
    struct __GraphicsShmBuffer* buffer = storage;
    GrantTokenOptions_t         options = { 0 };
    GrantToken_t                token;
    oserr_t                     status;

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

static const struct GraphicsClientViewOps g_shmClientViews = {
    .Export = __ExportClientView,
    .Revoke = __RevokeClientView
};

static const struct GraphicsStorageOps g_shmStorage = {
    .Create = __Create,
    .Destroy = __Destroy,
    .BeginCpu = __BeginCpu,
    .EndCpu = __EndCpu,
    .ClientViews = &g_shmClientViews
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
    const struct __GraphicsShmBuffer* buffer = storage;

    return &buffer->Handle;
}
