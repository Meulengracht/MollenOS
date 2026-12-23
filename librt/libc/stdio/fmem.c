/**
 * Copyright 2023, Philip Meulengracht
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
 *
 */

#include <errno.h>
#include <internal/_io.h>
#include <internal/_file.h>
#include <io.h>
#include <ioctl.h>
#include <os/syslog.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The memory of a stream. Buffer has room for Capacity bytes, and the first Length
// of them are the contents. Reads end at Length, and writes at Capacity. No byte
// outside of the buffer is ever touched. Cleanup says that the stream allocated the
// buffer. Otherwise it belongs to the caller of fmemopen.
struct MemoryStream {
    void*  Buffer;
    size_t Capacity;
    size_t Length;
    size_t Position;
    bool   Cleanup;
};

static oserr_t __memstream_read(stdio_handle_t*, void*, size_t, size_t*);
static oserr_t __memstream_write(stdio_handle_t*, const void*, size_t, size_t*);
static oserr_t __memstream_resize(stdio_handle_t*, long long);
static oserr_t __memstream_seek(stdio_handle_t*, int, off64_t, long long*);
static oserr_t __memstream_ioctl(stdio_handle_t*, int, va_list);
static void    __memstream_close(stdio_handle_t*, int);

stdio_ops_t g_fmemOps = {
    .read = __memstream_read,
    .write = __memstream_write,
    .resize = __memstream_resize,
    .seek = __memstream_seek,
    .ioctl = __memstream_ioctl,
    .close = __memstream_close
};

// Sets the contents and the position that a stream starts with. "r" takes the whole
// buffer as contents, "w" starts empty, and "a" goes on at the first zero byte.
static void
__memstream_start(
        _In_ struct MemoryStream* memoryStream,
        _In_ int                  flags)
{
    if (flags & O_APPEND) {
        memoryStream->Length = strnlen(memoryStream->Buffer, memoryStream->Capacity);
        memoryStream->Position = memoryStream->Length;
    } else if (flags & O_TRUNC) {
        memoryStream->Length = 0;
        ((char*)memoryStream->Buffer)[0] = 0;
    } else {
        memoryStream->Length = memoryStream->Capacity;
    }
}

static struct MemoryStream*
__memstream_new(
        _In_ void*  buffer,
        _In_ size_t length,
        _In_ int    flags)
{
    struct MemoryStream* memoryStream;

    memoryStream = malloc(sizeof(struct MemoryStream));
    if (memoryStream == NULL) {
        return NULL;
    }

    if (buffer == NULL) {
        memoryStream->Buffer = calloc(1, length);
        if (memoryStream->Buffer == NULL) {
            free(memoryStream);
            return NULL;
        }
        memoryStream->Cleanup = true;
    } else {
        memoryStream->Buffer  = buffer;
        memoryStream->Cleanup = false;
    }
    memoryStream->Capacity = length;
    memoryStream->Position = 0;
    __memstream_start(memoryStream, flags);
    return memoryStream;
}

static void
__memstream_delete(
        _In_ struct MemoryStream* memoryStream)
{
    if (memoryStream == NULL) {
        return;
    }

    if (memoryStream->Cleanup) {
        free(memoryStream->Buffer);
    }
    free(memoryStream);
}

FILE* fmemopen(void *buf, size_t size, const char *mode)
{
    int                  flags;
    struct MemoryStream* memoryStream;
    stdio_handle_t*      object;
    FILE*                stream;
    int                  status;

    if (size == 0 || mode == NULL) {
        errno = EINVAL;
        return NULL;
    }

    if (__fmode_to_flags(mode, &flags)) {
        errno = EINVAL;
        return NULL;
    }

    memoryStream = __memstream_new(buf, size, flags);
    if (memoryStream == NULL) {
        return NULL;
    }

    status = stdio_handle_create(
            -1,
            flags | O_NOINHERIT,
            0,
            FMEM_SIGNATURE,
            memoryStream,
            &object
    );
    if (status) {
        __memstream_delete(memoryStream);
        return NULL;
    }

    status = stdio_handle_set_buffered(object, NULL, _fstreamflags(flags), _IOFBF);
    if (status) {
        // The close method frees the memory stream.
        if (stdio_handle_close(object)) {
            ERROR("fmemopen: closing the unfinished stream failed: errno %i", errno);
        }
        return NULL;
    }

    stream = stdio_handle_stream(object);
    stdio_handle_release(object);
    return stream;
}

// Returns how many bytes are left to read. A seek can go behind the contents.
static size_t
__memstream_unread(
        _In_ struct MemoryStream* memoryStream)
{
    if (memoryStream->Position >= memoryStream->Length) {
        return 0;
    }
    return memoryStream->Length - memoryStream->Position;
}

static oserr_t
__memstream_read(
        _In_  stdio_handle_t* handle,
        _In_  void*           buffer,
        _In_  size_t          length,
        _Out_ size_t*         bytesRead)
{
    struct MemoryStream* memoryStream = handle->OpsContext;
    size_t               bytesToRead = __memstream_unread(memoryStream);

    // clamp to smallest size
    if (length < bytesToRead) {
        bytesToRead = length;
    }

    if (bytesToRead > 0) {
        memcpy(
                buffer,
                (char*)memoryStream->Buffer + memoryStream->Position,
                bytesToRead
        );
        memoryStream->Position += bytesToRead;
    }
    *bytesRead = bytesToRead;
    return OS_EOK;
}

static oserr_t
__memstream_write(
        _In_  stdio_handle_t* handle,
        _In_  const void*     buffer,
        _In_  size_t          length,
        _Out_ size_t*         bytesWritten)
{
    struct MemoryStream* memoryStream = handle->OpsContext;
    size_t               bytesToWrite = memoryStream->Capacity - memoryStream->Position;

    if (bytesToWrite < 1) {
        return OS_EBUFFER;
    }

    // Clamp to smallest size
    if (length < bytesToWrite) {
        bytesToWrite = length;
    }

    // Write the actual data first
    memcpy(
            (char*)memoryStream->Buffer + memoryStream->Position,
            buffer,
            bytesToWrite
    );
    memoryStream->Position += bytesToWrite;

    // Longer contents get a terminating zero. Contents that fill the buffer have no
    // room for one.
    if (memoryStream->Position > memoryStream->Length) {
        memoryStream->Length = memoryStream->Position;
        if (memoryStream->Length < memoryStream->Capacity) {
            ((char*)memoryStream->Buffer)[memoryStream->Length] = 0;
        }
    }
    *bytesWritten = bytesToWrite;
    return OS_EOK;
}

// Changes the size of the contents. The buffer can belong to the caller of fmemopen,
// so it never grows. Everything behind the contents that remain becomes zero.
static oserr_t
__memstream_resize(
        _In_ stdio_handle_t* handle,
        _In_ long long       size)
{
    struct MemoryStream* memoryStream = handle->OpsContext;
    size_t               kept;

    if (size < 0 || (unsigned long long)size > memoryStream->Capacity) {
        return OS_EINVALPARAMS;
    }

    kept = (size_t)size < memoryStream->Length ? (size_t)size : memoryStream->Length;
    memset((char*)memoryStream->Buffer + kept, 0, memoryStream->Capacity - kept);
    memoryStream->Length = (size_t)size;
    return OS_EOK;
}

static oserr_t
__memstream_seek(
        _In_  stdio_handle_t* handle,
        _In_  int             origin,
        _In_  off64_t         offset,
        _Out_ long long*      positionOut)
{
    struct MemoryStream* memoryStream = handle->OpsContext;
    off64_t              position;

    if (origin == SEEK_CUR) {
        position = (off64_t)memoryStream->Position + offset;
    } else if (origin == SEEK_END) {
        position = (off64_t)memoryStream->Length + offset;
    } else {
        position = offset;
    }

    if (position < 0 || position > (off64_t)memoryStream->Capacity) {
        return OS_EINVALPARAMS;
    }

    memoryStream->Position = (size_t)position;
    *positionOut = position;
    return OS_EOK;
}

static oserr_t
__memstream_ioctl(
        _In_ stdio_handle_t* handle,
        _In_ int             request,
        _In_ va_list         args)
{
    struct MemoryStream* memoryStream = handle->OpsContext;
    if ((unsigned int)request == FIONREAD) {
        int* bytesAvailableOut = va_arg(args, int*);
        if (bytesAvailableOut) {
            size_t bytesAvailable = __memstream_unread(memoryStream);
            *bytesAvailableOut = (int)bytesAvailable;
        }
        return OS_EOK;
    }
    return OS_ENOTSUPPORTED;
}

static void
__memstream_close(
        _In_ stdio_handle_t* handle,
        _In_ int             options)
{
    if (options & STDIO_CLOSE_FULL) {
        __memstream_delete(handle->OpsContext);
    }
}
