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

#include <errno.h>
#include <internal/_file.h>
#include <internal/_io.h>
#include <io.h>
#include <os/services/file.h>
#include <os/syslog.h>
#include <stdio.h>
#include <stdlib.h>
#include <os/mollenos.h>

FILE* freopen(
	_In_ const char* filename, 
	_In_ const char* mode, 
	_In_ FILE*       stream)
{
	stdio_handle_t* handle;
	int             flags;
	int             fd;

	// Sanitize parameters
	if ((filename == NULL && mode == NULL)
		|| stream == NULL || stream == stdin
		|| stream == stdout || stream == stderr) {
		_set_errno(EINVAL);
		return NULL;
	}

    if (__fmode_to_flags(mode, &flags)) {
        return NULL;
    }

    flockfile(stream);

	// Write what is left in the buffer while the old file is still open. Without a
	// filename the file stays, but its new access can be read-only. The C standard
	// ignores a failure to close the old file, so a failed write only gets logged.
	if ((stream->Flags & _IOMOD) && fflush(stream)) {
		WARNING("freopen: flushing descriptor %i failed: errno %i", stream->IOD, errno);
	}

	// Ok, if filename is not null we must open a new file
	if (filename != NULL) {
		// The stream lives on, so it is taken away from the old handle first.
		// Otherwise a close that fails leaves two handles with the same stream.
		handle = stdio_handle_acquire(stream->IOD);
		if (handle != NULL) {
			if (stdio_handle_stream(handle) == stream) {
				stdio_handle_set_stream(handle, NULL);
			}
			if (stdio_handle_close(handle)) {
				WARNING("freopen: closing descriptor %i failed: errno %i", stream->IOD, errno);
			}
		}

		// The number can belong to a new descriptor from here on. If the new file
		// cannot be opened, the stream stays closed: it refuses reads, writes and
		// seeks, and has nothing left to flush. The program still has to call
		// fclose, which frees it.
		stream->IOD = -1;
		stream->Flags &= ~(_IORW | _IOAPPEND | _IOMOD);

		// Open a new file descriptor
		fd = open(filename, flags, 0755);
		if (fd == -1) {
            funlockfile(stream);
			return NULL;
		}

		// The stream starts over without a buffer and gets a new one on its next
		// use. A buffer from setvbuf belongs to the program and is not freed.
		if (stream->Flags & _IOMYBUF) {
			free(stream->Base);
		}
		handle = stdio_handle_acquire(fd);
		stdio_handle_set_buffered(handle, stream, _fstreamflags(flags), _IOFBF);
		stdio_handle_release(handle);
	} else {
		if (mode != NULL) {
			oserr_t status;

			// TODO: support multiple types of streams
            status = ChangeFileHandleAccessFromFd(stream->IOD, _fopts(flags));
            (void)OsErrToErrNo(status);
		}
	}
	stream->Flags &= ~(_IOEOF | _IOERR);
    funlockfile(stream);
	return stream;
}
