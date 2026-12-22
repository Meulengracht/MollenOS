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

#include <errno.h>
#include <inet/socket.h>
#include <internal/_io.h>
#include <os/mollenos.h>
#include <os/services/net.h>

int getsockname(int iod, struct sockaddr* address_out, socklen_t* address_length_out)
{
    stdio_handle_t* handle = stdio_handle_acquire(iod);
    OSHandle_t      osHandle;
    oserr_t         oserr;

    // A descriptor that is not open is a bad descriptor (EBADF). An open
    // descriptor of another kind is not a socket (ENOTSOCK).
    if (handle == NULL) {
        _set_errno(EBADF);
        return -1;
    }

    if (stdio_handle_signature(handle) != NET_SIGNATURE) {
        stdio_handle_release(handle);
        _set_errno(ENOTSOCK);
        return -1;
    }

    // netd only needs the ID of the socket. The use is given back before the wait
    // for the answer, so a close on another thread can still end that wait.
    osHandle = handle->OSHandle;
    stdio_handle_release(handle);

    if (!address_out || !address_length_out) {
        _set_errno(EINVAL);
        return -1;
    }

    oserr = OSSocketAddress(
            &osHandle,
            SOCKET_ADDRESS_THIS,
            address_out,
            *address_length_out
    );
    if (oserr != OS_EOK) {
        return OsErrToErrNo(oserr);
    }
    *address_length_out = address_out->sa_len;
    return 0;
}
