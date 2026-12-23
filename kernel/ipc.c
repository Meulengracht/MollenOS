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

#include <os/barrier.h>
#include <ds/streambuffer.h>
#include <component/timer.h>
#include <debug.h>
#include <handles/global.h>
#include <handles/paths.h>
#include <handles/set.h>
#include <memoryspace.h>
#include <ioset.h>
#include <ipc_context.h>
#include <shm/shm.h>

/**
 * @brief What a send knows about its deadline. The clock is only read when a
 * message finds no room, and at most once per send.
 */
enum __DeadlineState {
    __DEADLINE_NOT_CHECKED,
    __DEADLINE_NOT_PASSED,
    __DEADLINE_PASSED
};

/**
 * @brief How the messages of one send wait for room.
 * Options holds the async context and the deadline that a wait gets. Deadline is
 * the kernel copy of the deadline, and is only valid when Options.deadline is not
 * NULL. DeadlineState keeps the answer of the clock for the next messages.
 */
struct __SendWait {
    streambuffer_rw_options_t Options;
    OSTimestamp_t             Deadline;
    enum __DeadlineState      DeadlineState;
};

// Reserves room for one packet in the receiver's ring. Returns the length of the
// packet, or 0 when there is no reservation.
//
// A send with a deadline first tries without waiting, so a ring with room costs
// no clock read. A 0 from that try means "no room now, or refused for good". The
// ring does not say which one it is. If the deadline has passed, the send fails
// in both cases. A wait would also fork a caller that has an async context, and
// the write loop would start over and fork again.
//
// If the deadline has not passed, the second try may wait. This is safe in both
// cases. A full ring is waited for as asked. A packet that is too large, or a
// ring that is disabled or ended, is refused again before any wait.
static size_t
__ReservePacket(
    _In_ streambuffer_t*            stream,
    _In_ size_t                     length,
    _In_ struct __SendWait*         wait,
    _In_ streambuffer_packet_ctx_t* packetCtx)
{
    streambuffer_rw_options_t tryOptions = { .flags = STREAMBUFFER_NO_BLOCK };
    OSTimestamp_t             now;
    size_t                    bytesReserved;

    if (wait->Options.deadline != NULL) {
        bytesReserved = streambuffer_write_packet_start(stream, length, &tryOptions, packetCtx);
        if (bytesReserved != 0) {
            return bytesReserved;
        }

        if (wait->DeadlineState == __DEADLINE_NOT_CHECKED) {
            SystemTimerGetMonotonicTime(&now);
            if (OSTimestampCompare(&now, &wait->Deadline) >= 0) {
                wait->DeadlineState = __DEADLINE_PASSED;
            } else {
                wait->DeadlineState = __DEADLINE_NOT_PASSED;
            }
        }

        if (wait->DeadlineState == __DEADLINE_PASSED) {
            return 0;
        }
    }
    return streambuffer_write_packet_start(stream, length, &wait->Options, packetCtx);
}

static oserr_t
__AllocateMessage(
    _In_  IPCMessage_t*              message,
    _In_  struct __SendWait*         wait,
    _In_  streambuffer_packet_ctx_t* packetCtx,
    _Out_ uuid_t*                    destinationGlobalHandleIDOut)
{
    streambuffer_t* stream;
    size_t          bytesAvailable;
    size_t          payloadLength = message->Length;
    size_t          bytesToAllocate;
    uuid_t          destinationGlobalHandleID;
    oserr_t         oserr;

    if (payloadLength > SIZE_MAX - sizeof(IPCMessageContext_t)) {
        return OS_EINVALPARAMS;
    }
    
    bytesToAllocate = sizeof(IPCMessageContext_t) + payloadLength;
        
    if (message->Address->Type == IPC_ADDRESS_HANDLE) {
        destinationGlobalHandleID = message->Address->Data.GlobalHandleID;
    } else if (message->Address->Type == IPC_ADDRESS_PATH) {
        oserr = LookupHandleByPath(message->Address->Data.Path, &destinationGlobalHandleID);
        if (oserr != OS_EOK) {
            return oserr;
        }
    } else {
        return OS_EINVALPARAMS;
    }

    oserr = SHMAcquireGlobalIPCBuffer(destinationGlobalHandleID, (void**)&stream);
    if (oserr != OS_EOK) {
        return oserr;
    }

    bytesAvailable = __ReservePacket(
        stream,
        bytesToAllocate,
        wait,
        packetCtx
    );
    if (!bytesAvailable) {
        ReleaseGlobalHandle(destinationGlobalHandleID);
        return OS_ENOENT;
    }
    
    *destinationGlobalHandleIDOut = destinationGlobalHandleID;
    return OS_EOK;
}

static void
__WriteMessage(
    _In_ IPCMessage_t*              message,
    _In_ streambuffer_packet_ctx_t* packetCtx,
    _In_ IPCMessageContext_t*       context)
{
    size_t payloadLength = packetCtx->_length - sizeof(IPCMessageContext_t);
    
    TRACE("__WriteMessage()");
    
    // The kernel supplied the process identity and validated the sender endpoint.
    streambuffer_write_packet_data(
        context,
        sizeof(IPCMessageContext_t),
        packetCtx
    );

    // Write only the payload length recorded in the successful reservation.
    streambuffer_write_packet_data(
        (void*)message->Payload,
        payloadLength,
        packetCtx
    );
}

static oserr_t
__SendMessage(
    _In_ IPCMessage_t*        message,
    _In_ struct __SendWait*   wait,
    _In_ MSContextSecurity_t* securityContext)
{
    IPCMessage_t              request;
    IPCMessageContext_t       context;
    streambuffer_packet_ctx_t packetContext;
    void*                     senderMapping;
    uuid_t                    destinationGlobalHandleID;
    oserr_t                   oserr;

    if (message == NULL) {
        return OS_EINVALPARAMS;
    }

    // Copy the request before checking the sender ID, so we use the same ID
    // even if the send blocks.
    request = *message;
    if (request.Address == NULL) {
        return OS_EINVALPARAMS;
    }

    context.SenderGroupGlobalHandleID = securityContext->GlobalHandleID;
    context.Capabilities = (uint32_t)securityContext->Capabilities;
    context.SenderGlobalHandleID = request.SenderHandleID;
    if (request.SenderHandleID != UUID_INVALID) {
        oserr = SHMAcquireIPCBufferReference(request.SenderHandleID, &senderMapping);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }

    oserr = __AllocateMessage(&request, wait, &packetContext, &destinationGlobalHandleID);
    if (oserr == OS_EOK) {
        __WriteMessage(&request, &packetContext, &context);
        streambuffer_write_packet_end(&packetContext);
        MarkHandle(destinationGlobalHandleID, IOSETIN);
        ReleaseGlobalHandle(destinationGlobalHandleID);
    }

    if (request.SenderHandleID != UUID_INVALID) {
        ReleaseGlobalHandle(request.SenderHandleID);
    }
    return oserr;
}

oserr_t
IpcContextSendMultiple(
    _In_ IPCMessage_t**    messages,
    _In_ int               messageCount,
    _In_ OSTimestamp_t*    deadline,
    _In_ OSAsyncContext_t* asyncContext)
{
    MSContextSecurity_t* secCtx;
    struct __SendWait    wait = {
        .Options = {
            .flags = 0,
            .async_context = asyncContext,
            .deadline = deadline,
        },
        .DeadlineState = __DEADLINE_NOT_CHECKED,
    };
    oserr_t              oserr;
    TRACE("IpcContextSendMultiple(count=%i)", messageCount);
    
    if (!messages || messageCount <= 0) {
        return OS_EINVALPARAMS;
    }

    // The deadline is an absolute time on the monotonic clock in user memory.
    // It is read once, here, and a synchronous send gets the kernel copy.
    // A wait that can fork (asyncContext != NULL) keeps the user pointer. The
    // forked thread goes on with a copy of this kernel stack at another
    // address, so a pointer to wait.Deadline would point into the stack of the
    // thread that has returned. The caller keeps its deadline until the call
    // completes. The copy below still checks that the deadline can be read.
    if (deadline != NULL) {
        oserr = MemorySpaceCopyFromUser(&wait.Deadline, deadline, sizeof(OSTimestamp_t));
        if (oserr != OS_EOK) {
            return oserr;
        }
        if (asyncContext == NULL) {
            wait.Options.deadline = &wait.Deadline;
        }
    }

    // All IPC messages must be sent from a valid security context.
    secCtx = MemorySpaceGetSecurityContext();
    if (!secCtx) {
        return OS_EPERMISSIONS;
    }
    
    for (int i = 0; i < messageCount; i++) {
        oserr_t status = __SendMessage(messages[i], &wait, secCtx);
        if (status != OS_EOK) {
            // todo store status in context and return incomplete
            return OS_EINCOMPLETE;
        }
    }
    return OS_EOK;
}
