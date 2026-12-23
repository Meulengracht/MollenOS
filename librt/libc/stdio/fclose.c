/**
 * MollenOS
 *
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
#include <os/syslog.h>

// Writes the buffer of a stream that is about to be closed. The caller holds its
// lock. Nobody can try the write again later, so data that cannot be written is
// given up. Returns 0, or -1 with errno set when data was lost.
static int
__write_last_data(
        _In_ FILE* stream)
{
    int error;

    if (!(stream->Flags & _IOMOD) || fflush(stream) == 0) {
        return 0;
    }

    // Everything was written, and only the seek back to an unread byte failed. The
    // position does not matter any more.
    if (!(stream->Flags & _IOMOD)) {
        return 0;
    }

    error = errno;
    WARNING("fclose: %i bytes of descriptor %i are lost: errno %i", stream->BytesValid, stream->IOD, error);
    stream->Flags &= ~(_IOMOD);
    __FILE_ResetBuffer(stream);
    _set_errno(error);
    return -1;
}

// Closes a stream whose lock the caller holds, and its descriptor. The lock and
// the use on handle are given back in every case. handle is the open descriptor
// of the stream, or NULL if there is none.
//
// A stream that is attached to its handle is only marked here. fflush(NULL) and
// the exit can be working on it at this moment, and they have a use on the handle.
// So the last use frees the stream together with the handle. The lock is released
// before the use, and a walk waits for the lock only while it has a use. Nobody
// can hold or wait for the lock when the stream is freed.
static int
__close_locked_stream(
        _In_ FILE*           stream,
        _In_ stdio_handle_t* handle)
{
    bool attached;

    // The exit and another thread can close the same stream. The first one marked
    // it, and the last use of its handle frees it.
    if (stream->Flags & _IOCLOSED) {
        funlockfile(stream);
        stdio_handle_release(handle);
        _set_errno(EBADFD);
        return -1;
    }

    // Protect the underlying IO descriptor from further use of the stream.
    attached = stdio_handle_stream(handle) == stream;
    if (attached) {
        stream->Flags |= _IOCLOSED;
    }
    stream->IOD = -1;
    funlockfile(stream);

    // A stream without a handle was closed with close(fileno(stream)) before. If
    // the handle has another stream, fdopen was called twice. Neither can be found
    // through a handle, so the stream is freed here.
    if (!attached) {
        stdio_stream_delete(stream);
    }

    if (handle == NULL) {
        _set_errno(EBADFD);
        return -1;
    }
    return stdio_handle_close(handle);
}

int fclose(FILE *stream)
{
    stdio_handle_t* handle;
    int             error;

    // Everything done during close is for a locked operation
    flockfile(stream);
    handle = stdio_handle_acquire(stream->IOD);
    if (__write_last_data(stream)) {
        // The stream and its descriptor are closed all the same. The lost data is
        // the error to report.
        error = errno;
        (void)__close_locked_stream(stream, handle);
        _set_errno(error);
        return EOF;
    }
    return __close_locked_stream(stream, handle);
}

int
stdio_handle_close_stream(
        _In_ stdio_handle_t* handle,
        _In_ FILE*           stream)
{
    flockfile(stream);

    // Lost data is logged. The exit only wants to know whether the descriptor closed.
    (void)__write_last_data(stream);
    return __close_locked_stream(stream, handle);
}
