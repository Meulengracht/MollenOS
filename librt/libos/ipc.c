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
#include <internal/_async.h>
#include <internal/_syscalls.h>
#include <os/handle.h>
#include <os/ipc.h>
#include <os/shm.h>
#include <os/usched/job.h>
#include <string.h>

// How long a job sleeps before it sends again when the kernel has no free wait
// record for it.
#define __SEND_RETRY_DELAY_US 1000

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

// Sleeps for __SEND_RETRY_DELAY_US, but not past the deadline of the send. Other
// jobs run meanwhile. They read the results that keep the wait records in use.
static oserr_t
__SleepBeforeRetry(
    _In_ const OSTimestamp_t* deadline)
{
    struct timespec until;
    OSTimestamp_t   wakeUp;

    if (usched_deadline_after_us(__SEND_RETRY_DELAY_US, &until) != 0) {
        ERROR("__SleepBeforeRetry: failed to read the clock: %i", errno);
        return OS_EUNKNOWN;
    }

    wakeUp.Seconds = until.tv_sec;
    wakeUp.Nanoseconds = until.tv_nsec;
    if (deadline != NULL && OSTimestampCompare(deadline, &wakeUp) < 0) {
        until.tv_sec = (time_t)deadline->Seconds;
        until.tv_nsec = (long)deadline->Nanoseconds;
    }

    if (usched_job_sleep(&until) != 0) {
        ERROR("__SleepBeforeRetry: failed to sleep: %i", errno);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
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
    oserr_t       oserr;

    if (!address || !data || !length) {
        _set_errno(EINVAL);
        return -1;
    }

    msg.SenderHandleID = handle->ID;
    msg.Address        = address;
    msg.Payload        = data;
    msg.Length         = length;

    for (;;) {
        oserr = Syscall_IPCSend(&msgArray, 1, deadline, asyncContext);
        if (asyncContext == NULL || (oserr != OS_EFORKED && oserr != OS_EBUSY)) {
            return oserr;
        }

        // Without a deadline OS_EBUSY means that the receiver has no room, and the
        // caller asked not to wait for it.
        if (oserr == OS_EBUSY && deadline == NULL) {
            return oserr;
        }

        // The receiver had no room and nothing was sent. With OS_EFORKED the
        // kernel wakes this job when the ring changes. The result of that wait
        // only says that the send must be made again. This is also right after
        // OS_ETIMEOUT. The kernel then sends the message if there is room by
        // now, and otherwise fails the send because its deadline has passed.
        // With OS_EBUSY no wait record was free, so nothing wakes this job.
        if (oserr == OS_EFORKED) {
            (void)__SyscallAwaitForkUntil(oserr, asyncContext, deadline);
        } else {
            oserr = __SleepBeforeRetry(deadline);
            if (oserr != OS_EOK) {
                return oserr;
            }
        }
        OSAsyncContextInitialize(asyncContext);
    }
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
