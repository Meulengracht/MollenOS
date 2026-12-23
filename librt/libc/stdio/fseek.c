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

#include "errno.h"
#include "io.h"
#include "internal/_file.h"
#include "internal/_io.h"
#include "stdio.h"

long long lseeki64(
	_In_ int        fd, 
	_In_ long long  offset, 
	_In_ int        whence)
{
    stdio_handle_t* handle   = stdio_handle_acquire(fd);
	long long       position = 0;
	oserr_t         oserr;

    if (handle == NULL) {
        _set_errno(EBADFD);
        return -1;
    }

	if (whence < 0 || whence > 2) {
		stdio_handle_release(handle);
		_set_errno(EINVAL);
		return -1;
	}

    if (!handle->Ops->seek) {
        stdio_handle_release(handle);
        _set_errno(ENOTSUP);
        return -1;
    }
	
	oserr = handle->Ops->seek(handle, whence, offset, &position);
	stdio_handle_release(handle);
	if (oserr != OS_EOK) {
		return -1;
	}
	return position;
}

long lseek(
	_In_ int  fd,
	_In_ long offset,
	_In_ int  whence)
{
	return (long)lseeki64(fd, offset, whence);
}

int fseeki64(
	_In_ FILE*      file, 
	_In_ long long  offset, 
	_In_ int        whence)
{
	stdio_handle_t* handle;
	bool            appending = false;
	int             ret;

	// Lock access to stream
	flockfile(file);

    // Ensure that we support the stream mode on this stream. The flag is also clear
    // for append mode, which can seek. The reads start at the new position then, and
    // the writes still go to the end of the file.
    if (!__FILE_CanSeek(file)) {
        handle = stdio_handle_acquire(file->IOD);
        if (handle != NULL) {
            appending = (handle->XTFlags & __IO_APPEND) != 0;
            stdio_handle_release(handle);
        }

        if (!appending) {
            funlockfile(file);
            errno = EACCES;
            return -1;
        }
    }

    // If the stream is open in binary mode, the new position is exactly offset bytes measured from the
    // beginning of the file if origin is SEEK_SET, from the current file position if origin is
    // SEEK_CUR, and from the end of the file if origin is SEEK_END.
    // Binary streams are not required to support SEEK_END, in particular if additional null bytes are output.

    // If the stream is open in text mode, the only supported values for offset
    // are zero (which works with any origin) and a value returned by an earlier call
    // to ftell on a stream associated with the same file (which only works with origin of SEEK_SET).
    if (file->Flags & (_FBYTE | _FWIDE)) {
        if ((whence == SEEK_CUR || whence == SEEK_END) && offset != 0) {
            funlockfile(file);
            errno = EINVAL;
            return -1;
        }
    }

    // A move from the current position to a byte that is in the buffer needs no
    // seek of the descriptor. The position behind the last byte counts as well.
    // After an ungetc the buffer must be dropped, as a seek ends the effect of it. An
    // unbuffered stream has only such characters in its buffer. Unwritten data in append
    // mode must be written before a move, or the next write would replace some of it.
    if (whence == SEEK_CUR && !(file->Flags & _IOUNGET) && !(appending && (file->Flags & _IOMOD)) &&
        offset >= -(long long)__FILE_BufferPosition(file) &&
        offset <= file->BytesValid - __FILE_BufferPosition(file)) {
        file->Current += offset;
        file->Flags &= ~(_IOEOF);
        funlockfile(file);
        return 0;
    }

    // The descriptor is not at the position of the stream, so the new position
    // is computed from the start of the file.
    if (whence == SEEK_CUR) {
        long long position = ftelli64(file);
        if (position == -1) {
            funlockfile(file);
            return -1;
        }
        offset += position;
        whence = SEEK_SET;
    }

    // Written data must be in the file before the descriptor moves. It can also
    // move the end of the file.
    if (file->Flags & _IOMOD) {
        ret = fflush(file);
        if (ret) {
            funlockfile(file);
            return ret;
        }
    }

    // The buffer is kept when the seek fails, so the stream stays where it was.
    ret = (lseeki64(file->IOD, offset, whence) == -1) ? -1 : 0;
    if (ret) {
        funlockfile(file);
        return ret;
    }
    __FILE_ResetBuffer(file);

    // A seek does not clear the error flag. Only clearerr and rewind do.
    file->Flags &= ~(_IOEOF);
	funlockfile(file);
	return 0;
}

int fseek(
	_In_ FILE*    stream,
	_In_ long int offset,
	_In_ int      origin)
{
	return fseeki64(stream, offset, origin);
}

int fseeko(
	_In_ FILE* stream,
	_In_ off_t offset,
	_In_ int   origin)
{
	return fseeki64(stream, offset, origin);
}
