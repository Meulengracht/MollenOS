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
 * Options holds the async context and the deadline that a wait gets. A message
 * only waits when there is a deadline, and never with STREAMBUFFER_NO_BLOCK in the
 * flags. Deadline is the kernel copy of the deadline, and is only valid when
 * Options.deadline is not NULL. DeadlineState keeps the answer of the clock for
 * the next messages.
 */
struct __SendWait {
    streambuffer_rw_options_t Options;
    OSTimestamp_t             Deadline;
    enum __DeadlineState      DeadlineState;
};

// Reserves room for one packet in the receiver's ring. Returns OS_EOK when the
// room is reserved. With any other result nothing is reserved and nothing was
// written.
//
// A try never waits, so a ring with room costs no clock read. A failed try means
// "no room now, or refused for good". Without a deadline the send ends there with
// OS_EBUSY, in both cases. Only a caller that names a deadline waits for room.
// When the deadline has passed, the send ends with OS_ETIMEOUT. Otherwise it waits
// for a change of the ring and tries again. The wait refuses a packet that the
// ring never takes.
//
// A thread sleeps in the wait. A caller with an async context gets a wait record,
// and the wait returns OS_EFORKED at once. This function returns that to its
// caller, and the job in userspace waits and then makes the whole send again.
// With a deadline OS_EBUSY means that no record was free, so the job must try
// again later.
static oserr_t
__ReservePacket(
    _In_ streambuffer_t*            stream,
    _In_ size_t                     length,
    _In_ struct __SendWait*         wait,
    _In_ streambuffer_packet_ctx_t* packetCtx)
{
    streambuffer_rw_options_t tryOptions = { .flags = STREAMBUFFER_NO_BLOCK };
    OSTimestamp_t             now;
    oserr_t                   oserr;

    for (;;) {
        if (streambuffer_write_packet_start(stream, length, &tryOptions, packetCtx) != 0) {
            return OS_EOK;
        }

        if (wait->Options.flags & STREAMBUFFER_NO_BLOCK) {
            return OS_EBUFFER;
        }

        if (wait->Options.deadline == NULL) {
            return OS_EBUSY;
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
            return OS_ETIMEOUT;
        }

        oserr = streambuffer_wait_packet_room(stream, length, &wait->Options);
        if (oserr == OS_ENOTSUPPORTED) {
            return OS_EBUSY;
        }

        // The ring changed or the wait was woken, so there can be room now.
        if (oserr != OS_EOK && oserr != OS_EINTERRUPTED) {
            return oserr;
        }
    }
}

static oserr_t
__AllocateMessage(
    _In_  IPCMessage_t*              message,
    _In_  struct __SendWait*         wait,
    _In_  streambuffer_packet_ctx_t* packetCtx,
    _Out_ uuid_t*                    destinationGlobalHandleIDOut)
{
    streambuffer_t* stream;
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

    oserr = __ReservePacket(
        stream,
        bytesToAllocate,
        wait,
        packetCtx
    );
    if (oserr != OS_EOK) {
        ReleaseGlobalHandle(destinationGlobalHandleID);
        return oserr;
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
    // It is read once, here, and every wait gets the kernel copy.
    if (deadline != NULL) {
        oserr = MemorySpaceCopyFromUser(&wait.Deadline, deadline, sizeof(OSTimestamp_t));
        if (oserr != OS_EOK) {
            return oserr;
        }
        wait.Options.deadline = &wait.Deadline;
    }

    // All IPC messages must be sent from a valid security context.
    secCtx = MemorySpaceGetSecurityContext();
    if (!secCtx) {
        return OS_EPERMISSIONS;
    }
    
    for (int i = 0; i < messageCount; i++) {
        oserr_t status = __SendMessage(messages[i], &wait, secCtx);
        if (i == 0 && (status == OS_EFORKED || status == OS_EBUSY || status == OS_ETIMEOUT)) {
            // Nothing was sent, so the caller can make the same send again.
            return status;
        }
        if (status != OS_EOK) {
            // todo store status in context and return incomplete
            return OS_EINCOMPLETE;
        }

        // A send with an async context starts again at its first message after a
        // wait. So once a message is sent, the next ones must not wait, or the
        // first ones would be sent twice.
        if (asyncContext != NULL) {
            wait.Options.flags = STREAMBUFFER_NO_BLOCK;
        }
    }
    return OS_EOK;
}
