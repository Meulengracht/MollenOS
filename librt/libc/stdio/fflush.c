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

#include <stdio.h>
#include <io.h>
#include <internal/_io.h>
#include <internal/_file.h>
#include <os/mollenos.h>

int fflush(
	_In_ FILE* file)
{
	long long position = -1;
	oserr_t   oserr;

	// If fflush is called with NULL argument
	// we need to flush all buffers present
	if (!file) {
        return io_buffer_flush_all(_IOMOD);
	}

    flockfile(file);
    // We only actually support flushing for buffered streams with
    // modified buffers. We do not do any sanity/permission/mode checks
    // here, but rather in io_buffer_flush which is some shared internal
    // flushing code.
    if (__FILE_IsBuffered(file)) {
        // The descriptor is behind the bytes of the buffer when these were read, or
        // once they are written. If some of them are unread, the descriptor must go
        // back to the position of the stream, as the next write starts there. A
        // stream that is only read does not need this.
        if (__FILE_CanWrite(file) && __FILE_BufferBytesForReading(file) > 0) {
            position = ftelli64(file);
            if (position == -1) {
                funlockfile(file);
                return -1;
            }
        }

        if (file->Flags & _IOMOD) {
            oserr = io_buffer_flush(file);
            if (oserr != OS_EOK) {
                // The bytes that were not written are still in the buffer.
                funlockfile(file);
                return OsErrToErrNo(oserr);
            }
        }

        if (position != -1 && lseeki64(file->IOD, position, SEEK_SET) == -1) {
            funlockfile(file);
            return -1;
        }
    }

    // For all streams and modes, we reset the internal buffer
    // to ensure 0 bytes are now valid.
    __FILE_ResetBuffer(file);
    funlockfile(file);
	return 0;
}
