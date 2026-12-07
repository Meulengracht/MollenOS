/**
 * Copyright 2020, Philip Meulengracht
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

//#define __TRACE

#define __need_minmax
#include <os/syslog.h>
#include <ds/streambuffer.h>
#include <errno.h>
#include <internal/_syscalls.h>
#include <os/handle.h>
#include <os/ipc.h>
#include <os/shm.h>
#include <string.h>

oserr_t
__Create(
        _In_ const char* key,
        _In_ size_t      length,
        _In_ OSHandle_t* handle)
{
    SHM_t shm = {
            .Key = key,
            .Flags = SHM_IPC,
            .Access = SHM_ACCESS_READ | SHM_ACCESS_WRITE,
            .Size = length
    };
    oserr_t oserr;

    oserr = SHMCreate(&shm, handle);
    if (oserr != OS_EOK) {
        return oserr;
    }
    return OS_EOK;
}

oserr_t
IPCContextCreate(
        _In_  size_t        length,
        _In_  IPCAddress_t* address,
        _Out_ OSHandle_t*   handleOut)
{
    const char* key = NULL;

    TRACE("IPCContextCreate(len=%u, addr=0x" PRIxIN ")", length, address);

    if (length == 0 || handleOut == NULL) {
        return OS_EINVALPARAMS;
    }

    if (address && address->Type == IPC_ADDRESS_PATH) {
        key = address->Data.Path;
    }
    return __Create(key, length, handleOut);
}

oserr_t
IPCContextSend(
    _In_ OSHandle_t*       handle,
    _In_ IPCAddress_t*     address,
    _In_ const void*       data,
    _In_ unsigned int      length,
    _In_ OSTimestamp_t*    deadline,
    _In_ OSAsyncContext_t* asyncContext)
{
    IPCMessage_t  msg;
    IPCMessage_t* msgArray = &msg;

    if (!address || !data || !length) {
        _set_errno(EINVAL);
        return -1;
    }

    msg.SenderHandleID = handle->ID;
    msg.Address        = address;
    msg.Payload        = data;
    msg.Length         = length;
    return Syscall_IPCSend(&msgArray, 1, deadline, asyncContext);
}

oserr_t
IPCContextRecv(
    _In_  OSHandle_t*          handle,
    _In_  void*                buffer,
    _In_  unsigned int         length,
    _In_  int                  flags,
    _In_  OSTimestamp_t*       deadline,
    _In_  OSAsyncContext_t*    asyncContext,
    _Out_ IPCMessageContext_t* msgContext,
    _Out_ size_t*              bytesReceived)
{
    size_t                    bytesAvailable;
    streambuffer_packet_ctx_t packetCtx;
    streambuffer_t*           stream;
    size_t                    payloadLength;
    streambuffer_rw_options_t rwOptions = {
        .flags = 0,
        .async_context = asyncContext,
        .deadline = deadline
    };
    TRACE("IPCContextRecv(async=%i, flags=0x%x)", asyncContext != NULL ? 1 : 0, flags);

    if (handle == NULL || buffer == NULL || length == 0 || msgContext == NULL || bytesReceived == NULL) {
        return OS_EINVALPARAMS;
    }

    if (flags & IPC_DONTWAIT) {
        rwOptions.flags |= STREAMBUFFER_NO_BLOCK;
    }
    
    stream         = SHMBuffer(handle);
    bytesAvailable = streambuffer_read_packet_start(stream, &rwOptions, &packetCtx);
    TRACE("IPCContextRecv bytes=%u", (uint32_t)bytesAvailable);
    if (!bytesAvailable) {
        msgContext->SenderGlobalHandleID = UUID_INVALID;
        *bytesReceived = 0;

        // A blocking read of an enabled ring only comes back empty when the
        // deadline passed.
        if (deadline != NULL && !(flags & IPC_DONTWAIT) &&
            !streambuffer_has_option(stream, STREAMBUFFER_DISABLED)) {
            return OS_ETIMEOUT;
        }
        return OS_EOK;
    }

    // Return the header separately in msgContext. bytesReceived must count only
    // the payload bytes copied, also when the buffer is too small for the packet.
    // Protocols use this count to check the payload against their declared length.
    if (bytesAvailable < sizeof(IPCMessageContext_t)) {
        streambuffer_read_packet_end(&packetCtx);
        msgContext->SenderGlobalHandleID = UUID_INVALID;
        *bytesReceived = 0;
        return OS_EPROTOCOL;
    }
    
    payloadLength = MIN((size_t)length, bytesAvailable - sizeof(IPCMessageContext_t));
    streambuffer_read_packet_data(msgContext, sizeof(IPCMessageContext_t), &packetCtx);
    streambuffer_read_packet_data(buffer, payloadLength, &packetCtx);
    streambuffer_read_packet_end(&packetCtx);

    *bytesReceived = payloadLength;
    return OS_EOK;
}
