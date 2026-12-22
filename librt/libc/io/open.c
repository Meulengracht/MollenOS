/**
 * Copyright 2017, Philip Meulengracht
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
 */

//#define __TRACE
#define __need_minmax
#include <os/syslog.h>
#include <errno.h>
#include <internal/_io.h>
#include <internal/_shm_transfer.h>
#include <io.h>
#include <os/handle.h>
#include <os/grants.h>
#include <os/services/file.h>
#include <os/memory.h>
#include <os/shm.h>
#include <os/mollenos.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

static oserr_t __file_read(stdio_handle_t*, void*, size_t, size_t*);
static oserr_t __file_write(stdio_handle_t*, const void*, size_t, size_t*);
static oserr_t __file_resize(stdio_handle_t*, long long);
static oserr_t __file_seek(stdio_handle_t*, int, off64_t, long long*);
static oserr_t __file_ioctl(stdio_handle_t*, int, va_list);
static void    __file_close(stdio_handle_t*, int);

#define BOM_MAX_LEN 4

static const struct bom_mode {
    const char*   name;
    long          len;
    unsigned int  flags;
    unsigned char identifier[BOM_MAX_LEN];
} supported_bom_modes[] = {
    { "UTF32BE", 4, __IO_UTF32 | __IO_BIGENDIAN, { 0x00, 0x00, 0xFE, 0xFF } },
    { "UTF32LE", 4, __IO_UTF32, { 0xFF, 0xFE, 0x00, 0x00 } },
    { "UTF16BE", 2, __IO_UTF16 | __IO_BIGENDIAN, { 0xFE, 0xFF } },
    { "UTF16LE", 2, __IO_UTF16, { 0xFF, 0xFE } },
    { "UTF8", 3,    __IO_UTF,   { 0xEF, 0xBB, 0xBF } },
    { NULL, 0, 0,               { 0 }}
};

stdio_ops_t g_fileOps = {
    .read = __file_read,
    .write = __file_write,
    .resize = __file_resize,
    .seek = __file_seek,
    .ioctl = __file_ioctl,
    .close = __file_close
};

static unsigned int __detect_filemode(int iod)
{
    char bomBuffer[BOM_MAX_LEN];
    int  bytesRead;

    bytesRead = read(iod, &bomBuffer[0], sizeof(bomBuffer));
    if (bytesRead > 0) {
        int i = 0;

        while (supported_bom_modes[i].name != NULL) {
            if (bytesRead >= supported_bom_modes[i].len &&
                !memcmp(&bomBuffer[0], &supported_bom_modes[i].identifier[0], supported_bom_modes[i].len)) {
                TRACE(STR("[__detect_filemode] mode automatically set to %s"), supported_bom_modes[i].name);
                lseek(iod, supported_bom_modes[i].len, SEEK_SET);
                return supported_bom_modes[i].flags;
            }
            i++;
        }
    }

    // not able to detect mode
    lseek(iod, 0, SEEK_SET);
    return 0;
}

// return -1 on fail and set errno
int open(const char* file, int flags, ...)
{
    int             status;
    oserr_t         osStatus;
    int             iod;
    stdio_handle_t* object;
    OSHandle_t      handle;
    unsigned int    mode = 0;
    va_list         ap;

    if (!file) {
        _set_errno(EINVAL);
        return -1;
    }

    // Extract mode flags
    if (flags & (O_CREAT | O_TMPFILE)) {
        va_start(ap, flags);
        mode = va_arg(ap, unsigned int);
        va_end(ap);
    }

    // Try to open the file by directly communicating with the file-service
    osStatus = OSOpenPath(
        file,
        _fopts(flags) | _faccess(flags),
        _fperms(mode),
        &handle
    );
    if (osStatus != OS_EOK) {
        return OsErrToErrNo(osStatus);
    }

    status = stdio_handle_create(
        -1,
        flags,
        0,
        FILE_SIGNATURE,
        NULL,
        &object
    );
    if (status) {
        OSHandleDestroy(&handle);
        return status;
    }
    
    stdio_handle_set_shared(object);
    stdio_handle_set_handle(object, &handle);

    // detect filemode automatically
    if (flags & O_TEXT) {
        unsigned int detectedMode;

        object->XTFlags &= ~__IO_TEXTMODE;
        detectedMode = __detect_filemode(stdio_handle_iod(object));
        object->XTFlags |= __IO_TEXTMODE;
        if (detectedMode) {
            object->XTFlags &= ~__IO_TEXTMASK;
            object->XTFlags |= detectedMode;
        }
    }

    iod = stdio_handle_iod(object);
    stdio_handle_release(object);
    return iod;
}

/**
 * File reads and writes pass through a shared memory (SHM) buffer, because the
 * file system can only reach memory it gets a grant token for. The caller's
 * buffer is ordinary process memory, so libc copies the data between it and
 * the SHM buffer.
 *
 * Each descriptor keeps one SHM buffer (its staging buffer) for its whole
 * life, so a read or write does not have to allocate, zero and map new pages.
 * The buffer is created on the first transfer, grows up to
 * FILE_TRANSFER_BUFFER_SIZE, and is released when the descriptor is closed.
 * Requests larger than the buffer are split into chunks of its size.
 *
 * The staging buffer is not cleared between chunks or calls. It only ever
 * holds data of this descriptor's file: data the file system returned, or
 * data that was sent to it. The file system that serves the file has already
 * seen all of it. New pages are zeroed by the kernel (SHM_CLEAN), so nothing
 * from other files or processes is exposed.
 *
 * One transfer at a time uses the staging buffer. When two threads transfer
 * on the same descriptor at once, the second one does not wait. It creates a
 * temporary SHM buffer and releases it again before its call returns.
 */

// Largest staging buffer, and so the largest chunk sent in one request.
#define FILE_TRANSFER_BUFFER_SIZE (256 * 1024)

enum __file_staging_state {
    __FILE_STAGING_IDLE,
    __FILE_STAGING_BUSY
};

/**
 * @brief Staging buffer of one file descriptor, stored in OpsContext.
 * state is __FILE_STAGING_BUSY while a transfer uses the buffer. shm is
 * invalid (UUID_INVALID) until the first transfer, and capacity is the size
 * of shm in bytes, a whole number of pages.
 */
struct __file_staging {
    atomic_int state;
    OSHandle_t shm;
    size_t     capacity;
};

static oserr_t
__file_shm_create(
    _In_  size_t      capacity,
    _Out_ OSHandle_t* shmOut)
{
    oserr_t status;

    status = SHMCreate(
        &(SHM_t) {
            .Flags = SHM_COMMIT | SHM_CLEAN,
            .Access = SHM_ACCESS_READ | SHM_ACCESS_WRITE,
            .Size = capacity
        },
        shmOut
    );
    if (status != OS_EOK) {
        ERROR("__file_shm_create: failed to create a %zu byte transfer buffer: %u", capacity, status);
    }
    return status;
}

// Round the request up to whole pages, limited to FILE_TRANSFER_BUFFER_SIZE.
static size_t
__file_transfer_capacity(
    _In_ size_t length)
{
    size_t pageSize = MemoryPageSize();
    size_t capacity = MIN(length, FILE_TRANSFER_BUFFER_SIZE);

    return ((capacity + pageSize - 1) / pageSize) * pageSize;
}

/**
 * @brief Moves length bytes between the caller's buffer and the file, through
 *        an SHM buffer of capacity bytes.
 *
 * One grant token covers the whole SHM buffer for the duration of the call
 * and is revoked at the end. Each chunk is copied into the SHM buffer before
 * a write, or out of it after a read. A short or failed chunk ends the call.
 *
 * @param shm SHM buffer to transfer through. Must be mapped for reading and writing.
 * @param capacity Size of shm in bytes. Must be a nonzero number of whole pages.
 * @param transferredOut Receives the number of bytes moved, also on failure.
 * @return OS_EOK, OS_EPROTOCOL if the file system reports more bytes than were
 *         requested, or the grant or file transfer error.
 */
static oserr_t
__file_transfer_chunks(
    _In_  stdio_handle_t* handle,
    _In_  OSHandle_t*     shm,
    _In_  size_t          capacity,
    _In_  void*           buffer,
    _In_  size_t          length,
    _In_  bool            write,
    _Out_ size_t*         transferredOut)
{
    SHMTransfer_t transfer;
    size_t        completed = 0;
    size_t        requested;
    size_t        transferred;
    void*         shared;
    oserr_t       status;
    oserr_t       revokeStatus;

    *transferredOut = 0;
    status = __SHMTransferCreate(
        shm->ID,
        0,
        capacity,
        write ? GrantTokenScopeRead : GrantTokenScopeRead | GrantTokenScopeWrite,
        &transfer
    );
    if (status != OS_EOK) {
        ERROR("__file_transfer_chunks: failed to create a grant token for buffer %u: %u", shm->ID, status);
        return status;
    }

    shared = SHMBuffer(shm);
    while (completed < length) {
        requested = MIN(capacity, length - completed);
        if (write) {
            memcpy(shared, (const char*)buffer + completed, requested);
        }

        transferred = 0;
        transfer.RequestedLength = (uint32_t)requested;
        status = OSTransferFileBuffer(
            handle->OSHandle.ID,
            &transfer,
            write,
            &transferred
        );
        if (transferred > requested) {
            status = OS_EPROTOCOL;
            break;
        }

        if (!write && transferred != 0) {
            memcpy((char*)buffer + completed, shared, transferred);
        }

        completed += transferred;
        if (status != OS_EOK || transferred < requested) {
            break;
        }
    }

    revokeStatus = OSGrantTokenRevoke(transfer.Token.ControlHandleID);
    if (revokeStatus != OS_EOK) {
        ERROR("__file_transfer_chunks: failed to revoke the grant token of buffer %u: %u", shm->ID, revokeStatus);
        if (status == OS_EOK) {
            status = revokeStatus;
        }
    }
    *transferredOut = completed;
    return status;
}

/**
 * @brief Returns the staging buffer record of a file descriptor, and creates
 *        it on first use.
 *
 * Descriptors made by dup() or inherited from a parent start without a
 * record, so it is created here instead of in open(). Two threads can get
 * here at the same time for the same descriptor. The compare-exchange keeps
 * the first record stored, and the other thread frees its own.
 *
 * @return The record, or NULL if no memory was available.
 */
static struct __file_staging*
__file_staging_get(
    _In_ stdio_handle_t* handle)
{
    struct __file_staging* staging;
    void*                  existing = NULL;

    staging = __atomic_load_n(&handle->OpsContext, __ATOMIC_ACQUIRE);
    if (staging != NULL) {
        return staging;
    }

    staging = malloc(sizeof(struct __file_staging));
    if (staging == NULL) {
        WARNING("__file_staging_get: no memory for the staging buffer record of descriptor %i", handle->IOD);
        return NULL;
    }
    atomic_init(&staging->state, __FILE_STAGING_IDLE);
    staging->shm = (OSHandle_t) { .ID = UUID_INVALID };
    staging->capacity = 0;

    if (!__atomic_compare_exchange_n(
            &handle->OpsContext,
            &existing,
            staging,
            false,
            __ATOMIC_ACQ_REL,
            __ATOMIC_ACQUIRE)) {
        free(staging);
        return existing;
    }
    return staging;
}

/**
 * @brief Makes sure the staging buffer holds at least capacity bytes.
 *
 * A smaller buffer is released and a new one of capacity bytes is created.
 * The buffer never shrinks. The caller must have set the state to
 * __FILE_STAGING_BUSY.
 *
 * @return OS_EOK, or the release or SHM creation error. After a failed
 *         creation the record has no buffer, and the next call tries again.
 */
static oserr_t
__file_staging_reserve(
    _In_ struct __file_staging* staging,
    _In_ size_t                 capacity)
{
    oserr_t status;

    if (staging->shm.ID != UUID_INVALID) {
        if (staging->capacity >= capacity) {
            return OS_EOK;
        }

        status = OSHandleRelease(&staging->shm);
        if (status != OS_EOK) {
            ERROR("__file_staging_reserve: failed to release staging buffer %u: %u", staging->shm.ID, status);
            return status;
        }
        staging->capacity = 0;
    }

    status = __file_shm_create(capacity, &staging->shm);
    if (status != OS_EOK) {
        staging->shm = (OSHandle_t) { .ID = UUID_INVALID };
        return status;
    }
    staging->capacity = capacity;
    return OS_EOK;
}

/**
 * @brief Transfers through a temporary SHM buffer that lives only for this
 *        call. Used when the staging buffer is in use by another thread, or
 *        its record could not be allocated.
 */
static oserr_t
__file_transfer_temporary(
    _In_  stdio_handle_t* handle,
    _In_  void*           buffer,
    _In_  size_t          length,
    _In_  bool            write,
    _Out_ size_t*         transferredOut)
{
    OSHandle_t shm;
    size_t     capacity = __file_transfer_capacity(length);
    oserr_t    status;
    oserr_t    releaseStatus;

    status = __file_shm_create(capacity, &shm);
    if (status != OS_EOK) {
        return status;
    }

    status = __file_transfer_chunks(handle, &shm, capacity, buffer, length, write, transferredOut);

    releaseStatus = OSHandleRelease(&shm);
    if (releaseStatus != OS_EOK) {
        ERROR("__file_transfer_temporary: failed to release transfer buffer %u: %u", shm.ID, releaseStatus);
    }
    return status;
}

static oserr_t
__file_transfer(
    _In_  stdio_handle_t* handle,
    _In_  void*           buffer,
    _In_  size_t          length,
    _In_  bool            write,
    _Out_ size_t*         transferredOut)
{
    struct __file_staging* staging;
    int                    expected = __FILE_STAGING_IDLE;
    oserr_t                status;

    *transferredOut = 0;
    if (length == 0) {
        return OS_EOK;
    }

    // Take the staging buffer if no other thread is using it. Otherwise this
    // call uses its own temporary buffer and does not wait.
    staging = __file_staging_get(handle);
    if (staging == NULL ||
        !atomic_compare_exchange_strong(&staging->state, &expected, __FILE_STAGING_BUSY)) {
        TRACE("__file_transfer: descriptor %i uses a temporary buffer", handle->IOD);
        return __file_transfer_temporary(handle, buffer, length, write, transferredOut);
    }

    status = __file_staging_reserve(staging, __file_transfer_capacity(length));
    if (status == OS_EOK) {
        status = __file_transfer_chunks(
            handle,
            &staging->shm,
            staging->capacity,
            buffer,
            length,
            write,
            transferredOut
        );
    }
    atomic_store(&staging->state, __FILE_STAGING_IDLE);
    return status;
}

/**
 * @brief Releases the staging buffer of this descriptor copy. Other copies of
 * the descriptor, made by dup() or inheritance, have their own staging buffers.
 * The open file itself is released by close().
 */
static void
__file_close(
    _In_ stdio_handle_t* handle,
    _In_ int             options)
{
    struct __file_staging* staging = handle->OpsContext;
    oserr_t                status;

    _CRT_UNUSED(options);
    if (staging == NULL) {
        return;
    }

    handle->OpsContext = NULL;
    if (staging->shm.ID != UUID_INVALID) {
        status = OSHandleRelease(&staging->shm);
        if (status != OS_EOK) {
            WARNING("__file_close: failed to release staging buffer %u of descriptor %i: %u",
                    staging->shm.ID, handle->IOD, status);
        }
    }
    free(staging);
}

static oserr_t
__file_read(
    _In_  stdio_handle_t* handle,
    _In_  void*           buffer,
    _In_  size_t          length,
    _Out_ size_t*         bytesReadOut)
{
    bool write = false;
    return __file_transfer(
        handle,
        buffer,
        length,
        write,
        bytesReadOut
    );
}

static oserr_t
__file_write(
    _In_  stdio_handle_t* handle,
    _In_  const void*     buffer,
    _In_  size_t          length,
    _Out_ size_t*         bytesWrittenOut)
{
    bool write = true;
    return __file_transfer(
        handle,
        (void*)buffer,
        length,
        write,
        bytesWrittenOut
    );
}

static oserr_t
__file_seek(stdio_handle_t* handle, int origin, off64_t offset, long long* position_out)
{
    oserr_t      status;
    UInteger64_t seekFinal;
    
    TRACE("stdio_file_op_seek(origin=%i, offset=%" PRIiIN ")", origin, offset);

    // If we search from SEEK_SET, just build offset directly
    if (origin != SEEK_SET) {
        UInteger64_t currentOffset;

        // Adjust for seek origin
        if (origin == SEEK_CUR) {
            status = OSGetFilePosition(handle->OSHandle.ID, &currentOffset);
            if (status != OS_EOK) {
                ERROR("failed to get file position");
                return status;
            }

            // Sanitize for overflow
            if ((size_t)currentOffset.QuadPart != currentOffset.QuadPart) {
                ERROR("file-offset-overflow");
                _set_errno(EOVERFLOW);
                return OS_EUNKNOWN;
            }
        } else {
            status = OSGetFileSize(handle->OSHandle.ID, &currentOffset);
            if (status != OS_EOK) {
                ERROR("failed to get file size");
                return status;
            }
        }
        seekFinal.QuadPart = currentOffset.QuadPart + offset;
    } else {
        seekFinal.QuadPart = offset;
    }

    // no reason to invoke the service
    if (origin == SEEK_CUR && offset == 0) {
        *position_out = (long long int)seekFinal.QuadPart;
        return OS_EOK;
    }

    // Now perform the seek
    status = OSSeekFile(handle->OSHandle.ID, &seekFinal);
    if (status == OS_EOK) {
        *position_out = (long long int)seekFinal.QuadPart;
        return OS_EOK;
    }
    TRACE("stdio::fseek::fail %u", status);
    *position_out = (off_t)-1;
    return status;
}

static oserr_t
__file_resize(stdio_handle_t* handle, long long resize_by)
{
    UInteger64_t size = { .QuadPart = (uint64_t)resize_by };
    return OSSetFileSize(handle->OSHandle.ID, &size);
}

static oserr_t
__file_ioctl(stdio_handle_t* handle, int request, va_list vlist)
{
    return OS_ENOTSUPPORTED;
}
