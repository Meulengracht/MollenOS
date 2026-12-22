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

#include "internal/_file.h"

//#define __TRACE
#include <assert.h>
#include <os/notification_queue.h>
#include <os/handle.h>
#include <os/syslog.h>
#include <os/mollenos.h>
#include <os/spinlock.h>
#include <ds/hashtable.h>
#include <errno.h>
#include <internal/_io.h>
#include <internal/_utils.h>
#include <io.h>
#include "private.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

// hashtable functions for g_stdioObjects
static uint64_t stdio_hash(const void* element);
static int      stdio_cmp(const void* element1, const void* element2);

// The table of open descriptors. g_stdioObjectsLock must be held for every
// access after StdioInitialize, also for a lookup, because adding or removing
// an entry moves other entries and can replace the storage of the table.
//
// It is a spinlock, as lookups run before the userspace scheduler is up and a
// lookup must never switch to another job. Hold it for the table operation
// only. Code that runs with the lock held must not flush, close, log or call
// any function that takes a descriptor number, as these look the descriptor up
// and would wait for the lock forever. Growing or shrinking the table
// allocates memory with the lock held. That is safe, as malloc and free use no
// descriptors.
//
// The lock protects the table, not the handles in it. A handle stays in memory
// while its use count (Uses) is above 0. The entry in the table counts as one
// use. A use is only taken with the lock held and the entry in the table, so a
// handle whose entry is gone gets no new users and its count reaches 0 once.
// Giving a use back needs no lock. The thread that gives back the last one
// cleans the handle up, which must happen without the lock.
//
// stdio_handle_get takes no use and is for the start-up code only (see private.h).
//
// A signal handler runs on the thread it interrupts. If that thread is inside
// the lock and the handler uses a descriptor, the handler waits for the lock
// forever. An exit() from a thread other than the primary one is such a case:
// it sends SIGEXIT to the primary thread, and the handler there closes every
// descriptor. The window is one table operation. This is accepted (2026-12-22),
// as the lock of malloc has the same weakness. Such a hang shows as a process
// that stops at its exit with one core busy.
static hashtable_t g_stdioObjects     = { 0 };
static spinlock_t  g_stdioObjectsLock = _SPN_INITIALIZER_NP;

extern stdio_ops_t g_fmemOps;
extern stdio_ops_t g_memstreamOps;
extern stdio_ops_t g_evtOps;
extern stdio_ops_t g_iosetOps;
extern stdio_ops_t g_fileOps;
extern stdio_ops_t g_pipeOps;
extern stdio_ops_t g_ipcOps;
extern stdio_ops_t g_netOps;

static oserr_t __null_read(stdio_handle_t*, void*, size_t, size_t*);
static oserr_t __null_write(stdio_handle_t*, const void*, size_t, size_t*);
static oserr_t __null_seek(stdio_handle_t*, int, off64_t, long long*);
static void    __null_close(stdio_handle_t*, int);

// Operations for NULL_SIGNATURE descriptors. A process that inherits no
// stdio gets stdin, stdout and stderr with this signature, and these streams
// go nowhere. Every descriptor gets a real operations table, so code that
// calls handle->Ops never has to check for a missing table. resize and ioctl
// stay NULL, and their callers report ENOTSUP like they do for other
// descriptors without them.
static stdio_ops_t g_stdioNullOps = {
    .read = __null_read,
    .write = __null_write,
    .seek = __null_seek,
    .close = __null_close
};

stdio_ops_t*
CRTSignatureOps(
        _In_ unsigned int signature)
{
    switch (signature) {
        case NULL_SIGNATURE: return &g_stdioNullOps;
        case FMEM_SIGNATURE: return &g_fmemOps;
        case MEMORYSTREAM_SIGNATURE: return &g_memstreamOps;
        case PIPE_SIGNATURE: return &g_pipeOps;
        case FILE_SIGNATURE: return &g_fileOps;
        case IPC_SIGNATURE: return &g_ipcOps;
        case EVENT_SIGNATURE: return &g_evtOps;
        case IOSET_SIGNATURE: return &g_iosetOps;
        case NET_SIGNATURE: return &g_netOps;
        default: {
            assert(0 && "unsupported io-descriptor signature");
        }
    }
    return NULL;
}

// A stream that goes nowhere has nothing to read, so a read is end of file.
static oserr_t
__null_read(
        _In_  stdio_handle_t* handle,
        _In_  void*           buffer,
        _In_  size_t          length,
        _Out_ size_t*         bytesRead)
{
    _CRT_UNUSED(handle);
    _CRT_UNUSED(buffer);
    _CRT_UNUSED(length);
    *bytesRead = 0;
    return OS_EOK;
}

// The data is dropped, but the write reports every byte as written. A write
// that failed would make printf in a service return an error, and a short
// write would make the stream code retry or mark the stream with an error.
static oserr_t
__null_write(
        _In_  stdio_handle_t* handle,
        _In_  const void*     buffer,
        _In_  size_t          length,
        _Out_ size_t*         bytesWritten)
{
    _CRT_UNUSED(handle);
    _CRT_UNUSED(buffer);
    *bytesWritten = length;
    return OS_EOK;
}

// The stream is always empty, so every position is 0. The text-mode read
// path calls seek without checking for it, which is why it is present.
static oserr_t
__null_seek(
        _In_  stdio_handle_t* handle,
        _In_  int             origin,
        _In_  off64_t         offset,
        _Out_ long long*      positionOut)
{
    _CRT_UNUSED(handle);
    _CRT_UNUSED(origin);
    _CRT_UNUSED(offset);
    *positionOut = 0;
    return OS_EOK;
}

// There is no context and no OS handle to release.
static void
__null_close(
        _In_ stdio_handle_t* handle,
        _In_ int             options)
{
    _CRT_UNUSED(handle);
    _CRT_UNUSED(options);
}

void
StdioConfigureStandardHandles(void)
{
    stdio_handle_t* stdoutHandle;
    stdio_handle_t* stdinHandle;
    stdio_handle_t* stderrHandle;
    int             status;
    // Make sure all default handles have been set for std. A process that
    // inherits no stdio gets NULL_SIGNATURE descriptors, whose operations drop
    // writes and read end of file. If the process wants to get output it must
    // reopen the stdout/stderr handles.
    // The process has only one thread here, so the use from the creation is
    // given back at once and the use of the table keeps each handle.
    stdoutHandle = stdio_handle_get(STDOUT_FILENO);
    if (!stdoutHandle) {
        status = stdio_handle_create(
                STDOUT_FILENO,
                0,
                __IO_TEXTMODE | __IO_NOINHERIT,
                NULL_SIGNATURE,
                0,
                &stdoutHandle
        );
        assert(status == 0);
        stdio_handle_release(stdoutHandle);
    }

    stdinHandle = stdio_handle_get(STDIN_FILENO);
    if (!stdinHandle) {
        status = stdio_handle_create(
                STDIN_FILENO,
                0,
                __IO_TEXTMODE | __IO_NOINHERIT,
                NULL_SIGNATURE,
                0,
                &stdinHandle
        );
        assert(status == 0);
        stdio_handle_release(stdinHandle);
    }

    stderrHandle = stdio_handle_get(STDERR_FILENO);
    if (!stderrHandle) {
        status = stdio_handle_create(
                STDERR_FILENO,
                0,
                __IO_TEXTMODE | __IO_NOINHERIT,
                NULL_SIGNATURE,
                0,
                &stderrHandle
        );
        assert(status == 0);
        stdio_handle_release(stderrHandle);
    }

    stdio_handle_set_buffered(stdoutHandle, NULL, _IOWR, _IOLBF); // we buffer stdout as default
    stdio_handle_set_buffered(stdinHandle, NULL, _IORD, _IOLBF); // we also buffer stdint as default
    stdio_handle_set_buffered(stderrHandle, NULL, _IOWR, _IONBF);
}

void
stdio_handle_enumerate(
        _In_ hashtable_enumfn callback,
        _In_ void*            context)
{
    spinlock_acquire(&g_stdioObjectsLock);
    hashtable_enumerate(&g_stdioObjects, callback, context);
    spinlock_release(&g_stdioObjectsLock);
}

/**
 * @brief Finds the handle with the lowest descriptor number above after that
 * matches. handle stays NULL when there is none.
 */
struct __handle_find_context {
    int                  after;
    stdio_handle_matchfn match;
    unsigned int         flags;
    stdio_handle_t*      handle;
};

// Called with g_stdioObjectsLock held.
static void
__find_entry(
        _In_ int         index,
        _In_ const void* element,
        _In_ void*       userContext)
{
    const struct stdio_object_entry* entry = element;
    struct __handle_find_context*    context = userContext;
    _CRT_UNUSED(index);

    if (entry->id <= context->after || !context->match(entry->handle, context->flags)) {
        return;
    }

    if (context->handle == NULL || entry->id < context->handle->IOD) {
        context->handle = entry->handle;
    }
}

stdio_handle_t*
stdio_handle_find(
        _In_ int                  after,
        _In_ stdio_handle_matchfn match,
        _In_ unsigned int         flags)
{
    struct __handle_find_context context = {
            .after  = after,
            .match  = match,
            .flags  = flags,
            .handle = NULL
    };

    // The use is taken in the same hold of the lock as the search, while the
    // entry of the handle is still in the table.
    spinlock_acquire(&g_stdioObjectsLock);
    hashtable_enumerate(&g_stdioObjects, __find_entry, &context);
    if (context.handle != NULL) {
        atomic_fetch_add(&context.handle->Uses, 1);
    }
    spinlock_release(&g_stdioObjectsLock);
    return context.handle;
}

// The descriptors are closed at exit in two steps. First the handles to close
// are collected while the table is enumerated, each with a use, then they are
// closed one by one. A close removes its entry from g_stdioObjects, which takes
// g_stdioObjectsLock and can shrink the table and free its storage, so no
// close may run from inside stdio_handle_enumerate.
//
// Other threads can still run and close descriptors at the same time. The close
// therefore goes by handle, as the number can belong to a new descriptor. The
// exit never waits for the uses of other threads. A handle that one of them
// still uses, for example in a recv that waits, is not cleaned up here. The
// kernel releases what is left when the process ends.

/**
 * @brief Collects the handles that __close_io_descriptors closes. The handles
 * array has room for capacity entries, and count says how many are stored. Each
 * stored handle has a use.
 */
struct __iod_collect_context {
    unsigned int     excludeFlags;
    stdio_handle_t** handles;
    int              capacity;
    int              count;
};

// A descriptor is closed unless it carries one of the excluded flags.
static bool
__should_close(
        _In_ const stdio_handle_t* handle,
        _In_ unsigned int          excludeFlags)
{
    return !(excludeFlags && (handle->XTFlags & excludeFlags));
}

// Closes a handle that the exit has collected, and gives its use back. A
// buffered stream is flushed and closed with it. A failed close leaves the
// descriptor open and is logged. EBADFD is no failure, as it means that another
// thread closed the descriptor in the meantime.
static void
__close_handle(
        _In_ stdio_handle_t* handle)
{
    FILE* stream = stdio_handle_stream(handle);
    int   iod = handle->IOD;
    int   status;

    if (stream != NULL) {
        status = stdio_handle_close_stream(handle, stream);
    } else {
        status = stdio_handle_close(handle);
    }

    if (status != 0 && errno != EBADFD) {
        WARNING("__close_io_descriptors: closing descriptor %i failed: errno %i", iod, errno);
    }
}

// Called with g_stdioObjectsLock held.
static void
__collect_entry(
        _In_ int         index,
        _In_ const void* element,
        _In_ void*       userContext)
{
    const struct stdio_object_entry* entry = element;
    struct __iod_collect_context*    context = userContext;
    _CRT_UNUSED(index);

    if (!__should_close(entry->handle, context->excludeFlags)) {
        return;
    }

    // Another thread can open descriptors after the list was sized. The ones
    // that do not fit are left open.
    if (context->count == context->capacity) {
        return;
    }

    // The use keeps the handle until __close_handle gives it back.
    atomic_fetch_add(&entry->handle->Uses, 1);
    context->handles[context->count++] = entry->handle;
}

// Closes the descriptors one at a time without a list. It is used when the
// list cannot be allocated. Each round looks up the lowest descriptor number
// above the one closed last, so a descriptor whose close fails and stays in
// the table is not tried again, and the loop ends after at most one round per
// descriptor.
static int
__close_io_descriptors_without_list(
        _In_ unsigned int excludeFlags)
{
    stdio_handle_t* handle;
    int             after = -1;
    int             filesClosed = 0;

    while ((handle = stdio_handle_find(after, __should_close, excludeFlags)) != NULL) {
        after = handle->IOD;
        __close_handle(handle);
        filesClosed++;
    }
    return filesClosed;
}

// Closes every descriptor that carries none of excludeFlags, and returns how
// many were closed. __CleanupSTDIO calls this twice at exit: first with
// __IO_PRIORITY excluded, then with nothing excluded to close the rest.
static int
__close_io_descriptors(
        _In_ unsigned int excludeFlags)
{
    struct __iod_collect_context context = {
        .excludeFlags = excludeFlags,
        .handles      = NULL,
        .capacity     = 0,
        .count        = 0
    };

    // The lock is not held while the list is allocated, so the table can
    // change before the handles are collected.
    spinlock_acquire(&g_stdioObjectsLock);
    context.capacity = (int)g_stdioObjects.element_count;
    spinlock_release(&g_stdioObjectsLock);
    if (context.capacity == 0) {
        return 0;
    }

    context.handles = malloc(sizeof(stdio_handle_t*) * context.capacity);
    if (context.handles == NULL) {
        ERROR("__close_io_descriptors: no memory for the list of %i descriptors, closing them one by one",
              context.capacity);
        return __close_io_descriptors_without_list(excludeFlags);
    }

    // A close takes g_stdioObjectsLock, so it is not held while the collected
    // handles are closed.
    stdio_handle_enumerate(__collect_entry, &context);
    for (int i = 0; i < context.count; i++) {
        __close_handle(context.handles[i]);
    }
    free(context.handles);
    return context.count;
}

static unsigned int
__oflags_to_xtflags(
        _In_ int oflags)
{
    unsigned int xtflags = 0;

    if (oflags & O_RDWR)             xtflags |= __IO_RW;
    else if (oflags & O_RDONLY)      xtflags |= __IO_READ;
    else if (oflags & O_WRONLY)      xtflags |= __IO_WRITE;
    if (oflags & O_APPEND)           xtflags |= __IO_APPEND;
    if (oflags & O_NOINHERIT)        xtflags |= __IO_NOINHERIT;

    if (oflags & O_TEXT)         xtflags |= __IO_TEXTMODE;
    else if (oflags & O_WTEXT)   xtflags |= __IO_WIDE;
    else if (oflags & O_U8TEXT)  xtflags |= __IO_UTF;
    else if (oflags & O_U16TEXT) xtflags |= __IO_UTF16;

    return xtflags;
}

// Creates a handle with two uses: one for the table entry that the caller adds,
// and one for the creator of the descriptor.
static stdio_handle_t*
__descriptor_new(
        _In_  int          iod,
        _In_  int          ioFlags,
        _In_  unsigned int wxFlags,
        _In_  unsigned int signature,
        _In_  void*        opsCtx)
{
    stdio_handle_t* handle;

    handle = (stdio_handle_t*)malloc(sizeof(stdio_handle_t));
    if (!handle) {
        return NULL;
    }
    memset(handle, 0, sizeof(stdio_handle_t));

    handle->IOD     = iod;
    handle->Signature = signature;
    handle->XTFlags = __IO_OPEN | wxFlags | __oflags_to_xtflags(ioFlags);
    handle->Ops = CRTSignatureOps(signature);
    handle->OpsContext = opsCtx;
    handle->Peek[0] = '\n';
    handle->Peek[1] = '\n';
    handle->Peek[2] = '\n';
    atomic_init(&handle->Uses, 2);
    return handle;
}

// Adds the handle to the table. The entry uses up one use, which the caller must
// have counted already. hashtable_set returns NULL for a new entry and
// also when the table could not grow, so the entry is looked up to tell the two
// apart. Both run under one hold of g_stdioObjectsLock, so another thread cannot
// close the descriptor in between and make a stored handle look like a failure.
static int
__descriptor_store(
        _In_ stdio_handle_t* handle)
{
    struct stdio_object_entry entry = {
            .id     = handle->IOD,
            .handle = handle
    };
    int stored;

    spinlock_acquire(&g_stdioObjectsLock);
    hashtable_set(&g_stdioObjects, &entry);
    stored = hashtable_get(&g_stdioObjects, &entry) != NULL;
    spinlock_release(&g_stdioObjectsLock);
    return stored ? 0 : -1;
}

int stdio_handle_create(
        _In_  int              iod,
        _In_  int              ioFlags,
        _In_  unsigned int     xtFlags,
        _In_  unsigned int     signature,
        _In_  void*            opsCtx,
        _Out_ stdio_handle_t** handleOut)
{
    stdio_handle_t* handle;
    int             allocatedIOD;

    // the bitmap allocator handles both cases if we want to allocate a specific
    // or just the first free fd
    allocatedIOD = stdio_bitmap_allocate(iod);
    if (allocatedIOD == -1) {
        _set_errno(EMFILE);
        return -1;
    }

    handle = __descriptor_new(
            allocatedIOD,
            ioFlags,
            xtFlags,
            signature,
            opsCtx
    );
    if (handle == NULL) {
        stdio_bitmap_free(allocatedIOD);
        _set_errno(ENOMEM);
        return -1;
    }

    if (__descriptor_store(handle)) {
        ERROR("stdio_handle_create: no memory to add descriptor %i to the table", allocatedIOD);
        stdio_bitmap_free(allocatedIOD);
        free(handle);
        _set_errno(ENOMEM);
        return -1;
    }
    *handleOut = handle;
    return EOK;
}

// Takes the entry of a descriptor out of the table and returns its handle. The
// use of the entry passes to the caller. Only one thread gets the handle when
// several close the same descriptor, the others get NULL. When expected is set,
// the entry must belong to that handle, as the number can be in use again for
// another one. The number stays reserved.
static stdio_handle_t*
__descriptor_remove(
        _In_ int                   iod,
        _In_ const stdio_handle_t* expected)
{
    struct stdio_object_entry  key = { .id = iod };
    struct stdio_object_entry* entry;
    stdio_handle_t*            handle = NULL;

    spinlock_acquire(&g_stdioObjectsLock);
    entry = hashtable_get(&g_stdioObjects, &key);
    if (entry != NULL && (expected == NULL || entry->handle == expected)) {
        handle = entry->handle;
        hashtable_remove(&g_stdioObjects, &key);
    }
    spinlock_release(&g_stdioObjectsLock);
    return handle;
}

void
stdio_stream_delete(
        _In_ FILE* stream)
{
    free(stream->_tmpfname);
    if (stream->Flags & _IOMYBUF) {
        free(stream->Base);
    }
    free(stream);
}

// Frees the stream of a handle that has no uses left, if fclose was called on it.
// The walks of fflush(NULL) and the exit only use a stream with a use on its
// handle, so none of them has it, or its lock, any more. A stream that was not
// closed still belongs to the program, for example after close(fileno(stream)).
static void
__descriptor_free_stream(
        _In_ stdio_handle_t* handle)
{
    if (handle->Stream != NULL && (handle->Stream->Flags & _IOCLOSED)) {
        stdio_stream_delete(handle->Stream);
        handle->Stream = NULL;
    }
}

// Frees a handle that has no uses left. The OS handle of a shared descriptor
// must be released before this. The close method then frees what belongs to this
// descriptor copy only, such as the staging buffer of a file. It does not get
// STDIO_CLOSE_FULL, because other copies may still use the OS handle.
static void
__descriptor_destroy(
        _In_ stdio_handle_t* handle)
{
    int options = 0;

    // Persistent descriptors must not release their operation context, so
    // only request a full close for other descriptors.
    if (!handle->Shared && !(handle->XTFlags & __IO_PERSISTANT)) {
        options |= STDIO_CLOSE_FULL;
    }

    // If the implementation has a close method, we invoke that to
    // do any neccessary cleanup.
    if (handle->Ops->close) {
        handle->Ops->close(handle, options);
    }

    // If an OS handle is in use, we free that for the underlying system.
    if (!handle->Shared && handle->OSHandle.ID != UUID_INVALID) {
        OSHandleDestroy(&handle->OSHandle);
    }
    __descriptor_free_stream(handle);
    free(handle);
}

// Finishes a close after __descriptor_remove. The caller gives back uses at
// once: the one of the entry, and its own if it has one.
//
// If others still use the handle, the number is free from here on, and the last
// of them cleans up in stdio_handle_release. Otherwise the clean up runs here.
// The number is then freed last, because a failed release of the OS handle puts
// the entry back under the same number.
static int
__descriptor_close(
        _In_ stdio_handle_t* handle,
        _In_ int             uses)
{
    int     iod = handle->IOD;
    oserr_t oserr = OS_EOK;

    if (atomic_fetch_sub(&handle->Uses, uses) != uses) {
        stdio_bitmap_free(iod);
        return 0;
    }

    // Shared descriptors use a registered handle across local aliases. A
    // failed final release keeps the descriptor available for a close retry;
    // in particular, a failed SHM unmap must not discard the attachment state.
    if (handle->Shared) {
        oserr = OSHandleRelease(&handle->OSHandle);
        if (oserr != OS_EOK) {
            // The stream is gone after an fclose, also when the close fails.
            __descriptor_free_stream(handle);
            atomic_store(&handle->Uses, 1);
            if (__descriptor_store(handle) == 0) {
                return OsErrToErrNo(oserr);
            }

            // Without an entry nobody can retry. The OS handle stays open until
            // the process ends, and the rest is freed below.
            ERROR("__descriptor_close: no memory to keep descriptor %i after its release failed: %u",
                  iod, oserr);
        }
    }
    __descriptor_destroy(handle);
    stdio_bitmap_free(iod);

    // The clean up can change errno, so it is set last.
    return oserr == OS_EOK ? 0 : OsErrToErrNo(oserr);
}

int
stdio_handle_close(
        _In_ stdio_handle_t* handle)
{
    if (__descriptor_remove(handle->IOD, handle) == NULL) {
        stdio_handle_release(handle);
        _set_errno(EBADFD);
        return -1;
    }
    return __descriptor_close(handle, 2);
}

int
stdio_handle_close_iod(
        _In_ int iod)
{
    stdio_handle_t* handle;

    handle = __descriptor_remove(iod, NULL);
    if (handle == NULL) {
        _set_errno(EBADFD);
        return -1;
    }
    return __descriptor_close(handle, 1);
}

stdio_handle_t*
stdio_handle_acquire(
        _In_ int iod)
{
    struct stdio_object_entry* entry;
    stdio_handle_t*            handle = NULL;

    // The use is taken before the lock is released. After that another thread
    // can remove the entry and give back its use.
    spinlock_acquire(&g_stdioObjectsLock);
    entry = hashtable_get(&g_stdioObjects, &(struct stdio_object_entry) { .id = iod });
    if (entry != NULL) {
        handle = entry->handle;
        atomic_fetch_add(&handle->Uses, 1);
    }
    spinlock_release(&g_stdioObjectsLock);
    return handle;
}

void
stdio_handle_release(
        _In_ stdio_handle_t* handle)
{
    oserr_t oserr;
    int     error;

    if (handle == NULL || atomic_fetch_sub(&handle->Uses, 1) != 1) {
        return;
    }

    // The descriptor was closed while this caller used it, and its number may
    // belong to another handle by now. The caller has set errno for its own
    // result, so the clean up must not change it.
    error = errno;
    if (handle->Shared) {
        oserr = OSHandleRelease(&handle->OSHandle);
        if (oserr != OS_EOK) {
            // close() has already returned, so nobody can retry. The OS handle
            // stays open until the process ends.
            ERROR("stdio_handle_release: releasing the OS handle of closed descriptor %i failed: %u",
                  handle->IOD, oserr);
        }
    }
    __descriptor_destroy(handle);
    _set_errno(error);
}

int
stdio_handle_clone(
    _In_  stdio_handle_t*  handle,
    _Out_ stdio_handle_t** handleOut)
{
    stdio_handle_t* duplicated;
    unsigned int    flags;
    oserr_t         oserr;
    int             status;

    if (handle == NULL || handleOut == NULL) {
        _set_errno(EINVAL);
        return -1;
    }

    // Copies of these descriptors share a registered handle across local
    // aliases. Other kinds keep their existing context-close policy until
    // their lifecycle is migrated.
    flags = handle->XTFlags;
    if (!handle->Shared) {
        flags |= __IO_PERSISTANT;
    }

    status = stdio_handle_create(-1, 0, flags, handle->Signature, NULL, &duplicated);
    if (status) {
        return status;
    }

    duplicated->Shared = handle->Shared;

    // The copy is registered first, so a failed reference only has to undo
    // the registration.
    if (handle->OSHandle.ID != UUID_INVALID) {
        oserr = OSHandlesAcquire(&handle->OSHandle);
        if (oserr != OS_EOK) {
            if (stdio_handle_close(duplicated)) {
                ERROR("stdio_handle_clone: closing the unfinished copy failed: errno %i", errno);
            }
            return OsErrToErrNo(oserr);
        }
        stdio_handle_set_handle(duplicated, &handle->OSHandle);
    }

    *handleOut = duplicated;
    return 0;
}

void stdio_handle_set_shared(
    _In_ stdio_handle_t* handle)
{
    if (!handle) {
        return;
    }

    handle->Shared = true;
}

int stdio_handle_set_handle(
    _In_ stdio_handle_t* handle,
    _In_ OSHandle_t*     osHandle)
{
    if (!handle) {
        return EBADF;
    }

    memcpy(&handle->OSHandle, osHandle, sizeof(OSHandle_t));
    return EOK;
}

int stdio_handle_set_buffered(
    _In_ stdio_handle_t* handle,
    _In_ FILE*           stream,
    _In_ uint16_t        flags,
    _In_ uint8_t         bufferMode)
{
    if (!handle) {
        return EBADFD;
    }
    
    if (!stream) {
        stream = (FILE*)malloc(sizeof(FILE));
        if (!stream) {
            return -1;
        }

        // TODO move to construct function
        memset(stream, 0, sizeof(FILE));
        usched_mtx_init(&stream->Lock, USCHED_MUTEX_RECURSIVE);
    }
    
    // Reset the stream structure
    stream->IOD        = handle->IOD;
    stream->Flags      = flags;
    stream->BufferMode = bufferMode;
    stream->Base       = NULL;
    stream->Current    = NULL;
    stream->BufferSize = 0;
    stream->BytesValid = 0;
    stream->_charbuf   = 0;
    stream->_tmpfname  = NULL;
    
    // associate the stream object
    stdio_handle_set_stream(handle, stream);
    return 0;
}

int stdio_handle_activity(stdio_handle_t* handle , int activity)
{
    oserr_t oserr = OSNotificationQueuePost(&handle->OSHandle, activity);
    if (oserr != OS_EOK) {
        OsErrToErrNo(oserr);
        return -1;
    }
    return 0;
}

void
stdio_handle_set_flags(
        _In_ stdio_handle_t* handle,
        _In_ unsigned int    xtFlags)
{
    if (!handle) {
        return;
    }
    handle->XTFlags |= xtFlags;
}

unsigned int
stdio_handle_signature(
        _In_ stdio_handle_t* handle)
{
    if (!handle) {
        return 0;
    }
    return handle->Signature;
}

void
stdio_handle_set_stream(
        _In_ stdio_handle_t* handle,
        _In_ FILE*           stream)
{
    spinlock_acquire(&g_stdioObjectsLock);
    handle->Stream = stream;
    spinlock_release(&g_stdioObjectsLock);
}

FILE*
stdio_handle_stream(
        _In_ stdio_handle_t* handle)
{
    FILE* stream;

    if (!handle) {
        return NULL;
    }

    spinlock_acquire(&g_stdioObjectsLock);
    stream = handle->Stream;
    spinlock_release(&g_stdioObjectsLock);
    return stream;
}

int
stdio_handle_iod(
        _In_ stdio_handle_t* handle)
{
    if (!handle) {
        return -1;
    }
    return handle->IOD;
}

stdio_handle_t* stdio_handle_get(int iod)
{
    struct stdio_object_entry* result;
    stdio_handle_t*            handle = NULL;

    // The entry is read before the lock is released, as it can move or be
    // freed after that.
    spinlock_acquire(&g_stdioObjectsLock);
    result = hashtable_get(&g_stdioObjects, &(struct stdio_object_entry) { .id = iod });
    if (result != NULL) {
        handle = result->handle;
    }
    spinlock_release(&g_stdioObjectsLock);
    return handle;
}

// Returns the stream of a standard descriptor, for stdin, stdout and stderr. The
// use on the handle is given back before the return, as the caller has no way to
// do it. So the stream is like any FILE* of the program: it must not be used after
// another thread calls fclose on it. After a close of the number alone the stream
// is still valid memory, but its reads and writes fail or, when the number is used
// again, reach the new descriptor.
FILE* __get_std_handle(int n)
{
    // Only allow direct lookup of STD* descriptors
    switch (n) {
        case STDOUT_FILENO:
        case STDIN_FILENO:
        case STDERR_FILENO: {
            stdio_handle_t* handle = stdio_handle_acquire(n);
            FILE*           stream = stdio_handle_stream(handle);
            stdio_handle_release(handle);
            return stream;
        } break;
        default: {
            break;
        }
    }
    return NULL;
}

// Returns the ID of the OS handle under a descriptor. The ID has no reference of its
// own. After another thread closed the last descriptor of the handle, calls that use
// the ID fail, as the process has no such handle any more. The kernel does not give
// the same ID to a new handle, so the ID never reaches another resource.
uuid_t GetNativeHandle(int iod)
{
    stdio_handle_t* handle = stdio_handle_acquire(iod);
    uuid_t          id;

    if (!handle) {
        return UUID_INVALID;
    }
    id = handle->OSHandle.ID;
    stdio_handle_release(handle);
    return id;
}

static uint64_t stdio_hash(const void* element)
{
    const struct stdio_object_entry* entry = element;
    return (uint64_t)entry->id;
}

static int stdio_cmp(const void* element1, const void* element2)
{
    const struct stdio_object_entry* entry1 = element1;
    const struct stdio_object_entry* entry2 = element2;
    return entry1->id == entry2->id ? 0 : -1;
}

void __CleanupSTDIO(void)
{
    // flush all file buffers and close handles
    io_buffer_flush_all(0xFFFFU);

    // close all handles that are not marked _PRIO, and then lastly
    // close the _PRIO handles
    __close_io_descriptors(__IO_PRIORITY);
    __close_io_descriptors(0);
}

void StdioInitialize(void)
{
    // initialize the hashtable of handles. The process has only one thread
    // here, so g_stdioObjectsLock is not needed yet.
    hashtable_construct(
        &g_stdioObjects,
        0,
        sizeof(struct stdio_object_entry),
        stdio_hash, stdio_cmp
    );

    // initialize subsystems for stdio
    stdio_bitmap_initialize();

    // register the cleanup handler
    atexit(__CleanupSTDIO);
}
