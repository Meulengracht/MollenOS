/**
 * Copyright 2022, Philip Meulengracht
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

#include <assert.h>
#include <ds/hashtable.h>
#include <errno.h>
#include <internal/_io.h>
#include <internal/_file.h>
#include <io.h>
#include <os/syslog.h>
#include <stdlib.h>
#include <string.h>

#include "private.h"

// Default buffer size of streams on files. Every fill or flush of the buffer
// is one request to the file system, which passes through filed, the file
// system and the storage driver. A larger buffer turns many small fread() and
// fwrite() calls into fewer of those requests. BUFSIZ stays 8192, because
// applications size the buffers they pass to setvbuf() from it.
#define FILE_STREAM_BUFFER_SIZE (64 * 1024)

/**
 * @brief Selects the size of the buffer that stdio allocates for a stream.
 *
 * @param stream Stream to allocate a buffer for. Streams that are not on a
 *               descriptor (IOD of -1) get BUFSIZ.
 * @return FILE_STREAM_BUFFER_SIZE for streams on files, otherwise BUFSIZ.
 */
static int
__io_buffer_default_size(
    _In_ FILE* stream)
{
    stdio_handle_t* handle;
    unsigned int    signature;

    if (__FILE_IsStrange(stream)) {
        return BUFSIZ;
    }

    // stdio_handle_signature returns 0 for a descriptor that is not open.
    handle = stdio_handle_acquire(stream->IOD);
    signature = stdio_handle_signature(handle);
    stdio_handle_release(handle);
    if (signature == FILE_SIGNATURE) {
        return FILE_STREAM_BUFFER_SIZE;
    }
    return BUFSIZ;
}

void io_buffer_allocate(FILE* stream)
{
    int bufferSize;

    // Is the stream really buffered?
    if (stream->BufferMode != _IONBF) {
        bufferSize = __io_buffer_default_size(stream);
        stream->Base = calloc(1, bufferSize);
        if (stream->Base) {
            stream->BufferSize = bufferSize;
            stream->Flags |= _IOMYBUF;
        } else {
            stream->Flags &= ~(_IOMYBUF | _IOUSRBUF);
            stream->BufferMode = _IONBF;
        }
    }

    // ensure the buffer still set to charbuf
    if (stream->BufferMode == _IONBF) {
        stream->Base = (char*)(&stream->_charbuf);
        stream->BufferSize = sizeof(stream->_charbuf);
    }
    __FILE_ResetBuffer(stream);
}

void io_buffer_ensure(FILE* stream)
{
    if (stream->Base) {
        return;
    }
    io_buffer_allocate(stream);
}

// Writes the buffer of a modified stream to its descriptor. A descriptor can take
// fewer bytes than it was given, so the rest is written until nothing is left. When
// a write fails, the bytes that were not written move to the start of the buffer.
// The descriptor is behind the bytes it took, so the next flush goes on there.
oserr_t
io_buffer_flush(
    _In_ FILE* file)
{
    int written = 0;
    int bytesWritten;
    int position;

    if (__FILE_IsStrange(file)) {
        return OS_ENOTSUPPORTED;
    }

    if (!__FILE_CanWrite(file)) {
        return OS_EPERMISSIONS;
    }

    // If there is no data to flush, then skip. This can happen for streams that
    // have no buffer, or just empty buffers.
    if (file->BytesValid == 0) {
        return OS_EOK;
    }

    // Do the actual flushing of the underlying IOD.
    while (written < file->BytesValid) {
        bytesWritten = write(file->IOD, file->Base + written, (unsigned int)(file->BytesValid - written));
        if (bytesWritten <= 0) {
            // There was an i/o error with the underlying implementation, or it
            // takes no more bytes. Trying again could go on forever.
            position = __FILE_BufferPosition(file) - written;
            file->Flags |= _IOERR;
            file->BytesValid -= written;
            memmove(file->Base, file->Base + written, file->BytesValid);
            file->Current = file->Base + (position > 0 ? position : 0);
            return OS_EDEVFAULT;
        }
        written += bytesWritten;
    }

    // Mark the stream as unmodified as long as there wasn't an error
    file->Flags &= ~(_IOMOD);
    __FILE_ResetBuffer(file);
    return OS_EOK;
}

// Says whether io_buffer_flush_all flushes the stream of a handle. Called with
// the descriptor table locked, so the stream cannot be freed here. The flush
// itself writes to the descriptor, and that write looks the descriptor up, so it
// must run later.
static bool
__should_flush(
        _In_ const stdio_handle_t* handle,
        _In_ unsigned int          flags)
{
    // Only descriptors opened as a FILE have a stream. Others, such as I/O
    // sets, events, sockets and IPC links, have no stream and nothing to flush.
    // exit() flushes all descriptors, so a NULL stream here crashed every
    // process that held one of them when it exited.
    return handle->Stream != NULL && (handle->Stream->Flags & flags) != 0;
}

// Flushes the streams one at a time, in the order of their descriptor numbers.
// Each round finds the next stream with the descriptor table locked and flushes
// it with the lock released. The use on the handle keeps the stream in memory
// until the flush is done, also when another thread calls fclose on it. A stream
// whose flush fails keeps its flags, but its number is passed by, so it is tried
// only once. Returns 0, or -1 with the errno of the last failure when a flush failed.
int
io_buffer_flush_all(
        _In_ uint16_t flags)
{
    stdio_handle_t* handle;
    FILE*           stream;
    int             after = -1;
    int             status = 0;
    int             error = 0;

    while ((handle = stdio_handle_find(after, __should_flush, flags)) != NULL) {
        after = handle->IOD;

        // freopen can take the stream away from the handle in the meantime.
        stream = stdio_handle_stream(handle);
        if (stream != NULL && fflush(stream) != 0) {
            status = -1;
            error = errno;
            WARNING("io_buffer_flush_all: flushing descriptor %i failed: errno %i", after, error);
        }
        stdio_handle_release(handle);
    }

    // The log and the flushes after the failed one can change errno.
    if (status != 0) {
        _set_errno(error);
    }
    return status;
}

void flockfile(FILE* stream)
{
    assert(stream != NULL);
    usched_mtx_lock(&stream->Lock);
}

int ftrylockfile(FILE* stream)
{
    if (stream == NULL) {
        return OS_EINVALPARAMS;
    }
    return usched_mtx_trylock(&stream->Lock);
}

void funlockfile(FILE* stream)
{
    assert(stream != NULL);
    usched_mtx_unlock(&stream->Lock);
}
