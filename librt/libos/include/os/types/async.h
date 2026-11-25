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

#ifndef __OS_TYPES_ASYNC_H__
#define	__OS_TYPES_ASYNC_H__

#include <os/osdefs.h>
#include <os/usched/usched.h>

/**
 * @brief The system call context is neccessary for system calls that want to support
 * asynchronous calls. We implement this to support green threads in userspace, where it's
 * unwanted to ever block. Instead the system call should keep running and allow the thread
 * to return immediately to userspace, and instead be signalled once the result is ready.
 */
typedef struct OSAsyncContext {
    uuid_t  NotificationHandle;
    oserr_t ErrorCode;
} OSAsyncContext_t;

/**
 * @brief One finished asynchronous wait, written by the kernel into an
 * asynchronous completion ring. Cookie is the address of the OSAsyncContext_t
 * that was passed when the wait started. Status is the result of the wait.
 */
typedef struct OSAsyncCompletion {
    uint64_t Cookie;
    oserr_t  Status;
    uint32_t Reserved;
} OSAsyncCompletion_t;

/**
 * @brief Layout of the shared memory (SHM_ASYNC) behind an asynchronous queue.
 *
 * The kernel writes completed waits into Entries and then advances WriteIndex.
 * The scheduler reads entries from ReadIndex up to WriteIndex and then advances
 * ReadIndex. Both indexes count entries since the ring was created and wrap at
 * UINT32_MAX, so an entry lives at index % Capacity. Capacity is a power of
 * two, which keeps that position continuous across the wrap. Sequence is advanced by
 * the kernel for every completion and every post on the queue. A scheduler
 * reads it before looking for work, and sleeps only while it is unchanged.
 *
 * The kernel keeps its own copy of WriteIndex and Capacity and never trusts the
 * values in this memory. ReadIndex is the only field it reads back.
 */
typedef struct OSAsyncCompletionRing {
    _Atomic(uint32_t)   WriteIndex;
    _Atomic(uint32_t)   ReadIndex;
    _Atomic(int)        Sequence;
    uint32_t            Capacity;
    OSAsyncCompletion_t Entries[];
} OSAsyncCompletionRing_t;

static inline void OSAsyncContextInitialize(OSAsyncContext_t* context) {
    context->NotificationHandle = usched_notification_handle();
    context->ErrorCode = OS_ESCSTARTED;
}

#endif //!__OS_TYPES_ASYNC_H__
