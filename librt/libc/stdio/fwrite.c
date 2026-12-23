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
 */

//#define __TRACE
#define __need_minmax
#include <os/syslog.h>
#include <errno.h>
#include <io.h>
#include <internal/_file.h>
#include <internal/_io.h>
#include <limits.h>
#include <stdint.h>
#include <os/mollenos.h>
#include <stdio.h>
#include <string.h>

static int
__prewrite_buffer(
        _In_ FILE*       stream,
        _In_ const void* buffer,
        _In_ int         count)
{
    int bytesAvailable = stream->BufferSize - __FILE_BufferPosition(stream);
    int bytesToWrite = MIN(bytesAvailable, count);
    if (bytesToWrite <= 0) {
        return 0;
    }

    TRACE("__prewrite_buffer: current=0x%llx, bytesToWrite=%i", stream->Current, bytesToWrite);
    memcpy(stream->Current, buffer, bytesToWrite);

    stream->Current += bytesToWrite;
    __FILE_UpdateBytesValid(stream);

    stream->Flags |= _IOMOD;
    return bytesToWrite;
}

size_t fwrite(const void* vptr, size_t size, size_t count, FILE* stream)
{
	size_t      wrcnt   = size * count;
	size_t      written = 0;
    const char* p = vptr;
    TRACE("fwrite(count=%u)", wrcnt);

	if (vptr == NULL || stream == NULL) {
		_set_errno(EINVAL);
		return 0;
	}

    // The number of bytes does not fit in a size_t, and no buffer can be that large.
    if (size != 0 && count > SIZE_MAX / size) {
        flockfile(stream);
        stream->Flags |= _IOERR;
        funlockfile(stream);
        _set_errno(EOVERFLOW);
        return 0;
    }

    // If zero bytes are requested, simply return. An error action is not
    // expected in this case.
    if (wrcnt == 0) {
        return 0;
    }

	flockfile(stream);
    if (!__FILE_CanWrite(stream)) {
        stream->Flags |= _IOERR;
        funlockfile(stream);
        errno = EACCES;
        return 0;
    }

    // Ensure a buffer is present if possible. We need it before reading
    io_buffer_ensure(stream);

    // The buffer has bytes that were read. They must not be written to the file, so
    // the flush drops them and moves the descriptor back to the first unread byte.
    if (__FILE_IsBuffered(stream) && !(stream->Flags & _IOMOD) && stream->BytesValid > 0) {
        if (fflush(stream)) {
            stream->Flags |= _IOERR;
            funlockfile(stream);
            return 0;
        }
    }

    // Fill the buffer before continuing, and flush if neccessary. A modified buffer
    // can be at its first byte after a seek, and its data must not be dropped.
    if (__FILE_IsBuffered(stream) && (__FILE_BufferPosition(stream) > 0 || (stream->Flags & _IOMOD))) {
        int bytesAvailable = stream->BufferSize - __FILE_BufferPosition(stream);
        int bytesWritten = __prewrite_buffer(stream, p, (int)MIN(wrcnt, INT_MAX));
        if (bytesWritten) {
            TRACE("fwrite: wrote %i bytes to internal buffer", bytesWritten);
            written += bytesWritten;
            wrcnt -= bytesWritten;
            p += bytesWritten;
        }

        // Should we flush?
        if (bytesWritten == bytesAvailable) {
            TRACE("fwrite: flushing write buffer");
            if (fflush(stream)) {
                // The flush has set the error flag when the write failed. What it
                // could not write is still in the buffer, with the bytes of this call
                // last. Those are taken out again, as the caller is told that they
                // were not written.
                int bytesLeft = MIN(stream->BytesValid, bytesWritten);
                stream->BytesValid -= bytesLeft;
                stream->Current = stream->Base + stream->BytesValid;
                funlockfile(stream);
                return (written - bytesLeft) / size;
            }
        }
    } else {
        // clear the ungetc buffer
        __FILE_ResetBuffer(stream);
    }

    // Because of pre-fill we can simplify the loop a bit. We can now make the assumption that
    // the buffer will be empty when entering the loop.
    while (wrcnt) {
        int bytesWritten;
        int chunkSize = MIN(wrcnt, INT_MAX);
        TRACE("fwrite: %u bytes left", wrcnt);

        // We cannot perform writing to the underlying IOD if this is
        // a strange resource
        if (__FILE_IsStrange(stream)) {
            stream->Flags |= _IOERR;
            break;
        }

        // There are now 2 cases, either the number of bytes to write are less
        // than what can fit in the buffer space, which means we just fill the buffer
        // and move on, or we need to write more than can fit.
        if (__FILE_IsBuffered(stream) && chunkSize < stream->BufferSize) {
            bytesWritten = __prewrite_buffer(stream, p, chunkSize);
            if (bytesWritten > 0) {
                stream->Flags |= _IOMOD;
            }
        } else {
            TRACE("fwrite: writing %u bytes directly", chunkSize);
            bytesWritten = write(stream->IOD, p, chunkSize);
        }
        TRACE("fwrite: wrote %i bytes", bytesWritten);

        // A descriptor that takes no byte at all would keep us here forever
        if (bytesWritten <= 0) {
            stream->Flags |= _IOERR;
            break;
        }
        written += bytesWritten;
        wrcnt -= bytesWritten;
        p += bytesWritten;
	}
	funlockfile(stream);
	return written / size;
}
