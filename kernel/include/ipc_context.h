/**
 * MollenOS
 *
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
 *
 * IP-Communication
 * - Implementation of inter-thread communication. 
 */

#ifndef __VALI_IPC_CONTEXT_H__
#define __VALI_IPC_CONTEXT_H__

#include <os/types/ipc.h>

/**
 * @brief Sends messages to the IPC contexts of other processes, in order.
 *
 * Without a deadline no message waits. The call ends at the first one whose
 * receiver has no room in its ring.
 *
 * With a deadline a message waits until there is room or the deadline passes.
 * Without an async context the calling thread sleeps, and the other messages of
 * the batch can wait as well.
 *
 * With an async context the calling thread never sleeps and is never forked. The
 * call puts a wait record on the ring, gives its handle references back and
 * returns OS_EFORKED. Nothing was sent then. The caller waits for the result in
 * asyncContext, which only says that it must look again, and makes the same call
 * again. Only the first message may wait like this. A later message without
 * room ends the batch.
 *
 * @param messages The messages to send.
 * @param messageCount Number of messages, at least 1.
 * @param deadline Absolute time on the monotonic clock at which the messages stop
 *                 waiting, or NULL to never wait. A time that has passed never
 *                 waits either.
 * @param asyncContext Async context of the calling job, or NULL.
 * @return OS_EOK when every message was sent. The next three mean that the first
 *         message was not sent, and nothing else either:
 *         OS_EBUSY without a deadline when the receiver has no room, or never
 *         takes a message of this size. With a deadline and an async context when
 *         no wait record was free. The caller then makes the call again a little
 *         later.
 *         OS_ETIMEOUT when the deadline passed before there was room.
 *         OS_EFORKED as described above.
 *         OS_EINCOMPLETE when a message was not sent for another reason, such as a
 *         receiver that is gone, or a later message had no room. The messages
 *         before it were sent. Other errors mean that the parameters were refused
 *         and nothing was sent.
 */
KERNELAPI oserr_t KERNELABI
IpcContextSendMultiple(
        _In_ IPCMessage_t**    messages,
        _In_ int               messageCount,
        _In_ OSTimestamp_t*    deadline,
        _In_ OSAsyncContext_t* asyncContext);

#endif //!__VALI_IPC_CONTEXT_H__
