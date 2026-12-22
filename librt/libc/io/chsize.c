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
#include <io.h>
#include <internal/_io.h>
#include <os/mollenos.h>
#include <stdio.h>

int chsize(
    _In_ int  fd,
    _In_ long size)
{
    stdio_handle_t* handle = stdio_handle_acquire(fd);
    oserr_t         oserr;

    if (handle == NULL) {
        errno = EBADFD;
        return -1;
    }

    if (handle->Ops->resize) {
        oserr = handle->Ops->resize(handle, size);
        stdio_handle_release(handle);
        if (oserr != OS_EOK) {
            return OsErrToErrNo(oserr);
        }
    } else {
        stdio_handle_release(handle);
        errno = ENOTSUP;
        return -1;
    }
	return EOK;
}
