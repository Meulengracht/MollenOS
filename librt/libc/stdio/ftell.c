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

#include <assert.h>
#include <errno.h>
#include <internal/_file.h>
#include <internal/_io.h>
#include <io.h>
#include <stdio.h>

long tell(
	_In_ int fd)
{
	return lseek(fd, 0, SEEK_CUR);
}

long long telli64(
	_In_ int fd)
{
	return lseeki64(fd, 0, SEEK_CUR);
}

// Returns whether every write to the descriptor goes to the end of the file.
static bool
__IsAppending(
        _In_ int iod)
{
    stdio_handle_t* handle = stdio_handle_acquire(iod);
    bool            result;

    if (handle == NULL) {
        return false;
    }
    result = (handle->XTFlags & __IO_APPEND) != 0;
    stdio_handle_release(handle);
    return result;
}

// Computes the position of a stream from base, the position of its
// descriptor. Written data starts at that position, as the buffer is not in the
// file yet. Data that was read ends there, so the unread bytes are taken off.
// An unbuffered stream only has characters that were pushed back.
//
// The result is wrong when the reads of a text stream dropped bytes, see
// __HandleAccess in core/utils.c.
static long long
__StreamPosition(
        _In_ FILE*     stream,
        _In_ long long base)
{
    long long position;

    if (stream->Flags & _IOMOD) {
        return base + __FILE_BufferPosition(stream);
    }

    // A character that was pushed back before the first byte of the file counts
    // as an unread byte, too.
    position = base - __FILE_BufferBytesForReading(stream);
    return position < 0 ? 0 : position;
}

long long
ftelli64(
	_In_ FILE *stream)
{
	long long position;

	if (!stream) {
		_set_errno(EINVAL);
		return -1LL;
	}
	
	flockfile(stream);

	// Written data of a descriptor in append mode goes to the end of the file, wherever
	// the descriptor is. The write moves it there, so it can be moved already.
	if ((stream->Flags & _IOMOD) && __IsAppending(stream->IOD)) {
		position = lseeki64(stream->IOD, 0, SEEK_END);
	} else {
		position = telli64(stream->IOD);
	}
	if (position == -1) {
		funlockfile(stream);
		return -1;
	}

    position = __StreamPosition(stream, position);
    funlockfile(stream);
    return position;
}

off_t ftello(
	_In_ FILE *stream)
{
	return (off_t)ftelli64(stream);
}

long ftell(
	_In_ FILE* stream)
{
	off_t offset = ftello(stream);
	if ((long)offset != offset) {
		_set_errno(EOVERFLOW);
		return -1L;
	}
	return offset;
}
