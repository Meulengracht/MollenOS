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

#include <os/syslog.h>
#include <os/mollenos.h>
#include <errno.h>
#include <internal/_file.h>
#include <internal/_io.h>
#include <io.h>

// The use on the handle is held for the whole call. After the lookup the number is
// not used again, as it can belong to another descriptor when this one is closed.
int write(int fd, const void* buffer, unsigned int length)
{
    stdio_handle_t* handle       = stdio_handle_acquire(fd);
    long long       position;
    size_t          bytesWritten = 0;
    int             res;
    oserr_t         oserr;
    TRACE("write(fd=%i, buffer=0x%" PRIxIN ", length=%u)", fd, buffer, length);

    // stdio_handle_acquire returns NULL for a descriptor that is not open. Report
    // it the same way read() does.
    if (!handle) {
        errno = EBADFD;
        return -1;
    }

    if (!handle->Ops->write) {
        stdio_handle_release(handle);
        errno = ENOTSUP;
        return -1;
    }

    // Don't write uneven bytes in case of UTF8/16
    if ((handle->XTFlags & __IO_UTF) == __IO_UTF && (length & 1)) {
        errno = EINVAL;
        res = -1;
        goto exit;
    }

    // If appending, go to EOF. Pipes are always appended to and cannot seek.
    if ((handle->XTFlags & __IO_APPEND) && handle->Ops->seek) {
        oserr = handle->Ops->seek(handle, SEEK_END, 0, &position);
        if (oserr != OS_EOK) {
            WARNING("write: seeking to the end of descriptor %i failed: %u", fd, oserr);
        }
    }

    // If we aren't in text mode, raw write the data without any text-processing
    oserr = handle->Ops->write(handle, (char*)buffer, length, &bytesWritten);
    if (oserr != OS_EOK) {
        res = OsErrToErrNo(oserr);
    } else {
        res = (int)bytesWritten;
    }

exit:
    stdio_handle_release(handle);
    TRACE("write return=%i (errno %i)", res, errno);
    return res;
}
