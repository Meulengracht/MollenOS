/**
 * Copyright 2026, Philip Meulengracht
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
 * Asynchronous queue. The calling rules are in os/async_queue.h, and the ring
 * layout is described with OSAsyncCompletionRing_t in os/types/async.h.
 */

//#define __TRACE

#include <internal/_syscalls.h>
#include <os/async_queue.h>
#include <os/handle.h>
#include <os/shm.h>
#include <os/syslog.h>
#include <string.h>

// One page holds the 16 byte ring header and 255 results. The kernel uses the
// largest power of two that fits, which is 128 entries.
#define __ASYNC_QUEUE_RING_SIZE 0x1000

oserr_t
OSAsyncQueueCreate(
    _Out_ OSAsyncQueue_t* queueOut)
{
    OSAsyncQueue_t queue;
    uuid_t         handleID;
    oserr_t        oserr;

    if (queueOut == NULL) {
        return OS_EINVALPARAMS;
    }
    memset(&queue, 0, sizeof(queue));

    oserr = SHMCreate(
        &(SHM_t) {
            .Flags = SHM_ASYNC,
            .Access = SHM_ACCESS_READ | SHM_ACCESS_WRITE,
            .Size = __ASYNC_QUEUE_RING_SIZE
        },
        &queue.Buffer
    );
    if (oserr != OS_EOK) {
        ERROR("OSAsyncQueueCreate: failed to create the ring buffer: %u", oserr);
        return oserr;
    }

    oserr = Syscall_AsyncQueueCreate(queue.Buffer.ID, &handleID);
    if (oserr != OS_EOK) {
        ERROR("OSAsyncQueueCreate: failed to create the queue: %u", oserr);
        OSHandleDestroy(&queue.Buffer);
        return oserr;
    }

    oserr = OSHandleWrap(handleID, OSHANDLE_NULL, NULL, true, &queue.Handle);
    if (oserr != OS_EOK) {
        ERROR("OSAsyncQueueCreate: failed to wrap queue %u: %u", handleID, oserr);
        (void)Syscall_HandleDestroy(handleID);
        OSHandleDestroy(&queue.Buffer);
        return oserr;
    }

    queue.Ring = SHMBuffer(&queue.Buffer);
    *queueOut = queue;
    return OS_EOK;
}

void
OSAsyncQueueDestroy(
    _In_ OSAsyncQueue_t* queue)
{
    if (queue == NULL) {
        return;
    }

    // The kernel keeps its own reference to the buffer until the queue is gone,
    // so the order only matters for this process's mapping.
    OSHandleDestroy(&queue->Handle);
    OSHandleDestroy(&queue->Buffer);
    queue->Ring = NULL;
}

int
OSAsyncQueueSequence(
    _In_ OSAsyncQueue_t* queue)
{
    return atomic_load_explicit(&queue->Ring->Sequence, memory_order_acquire);
}

oserr_t
OSAsyncQueueWait(
    _In_ OSAsyncQueue_t* queue,
    _In_ int             sequence,
    _In_ OSTimestamp_t*  deadline)
{
    if (queue == NULL) {
        return OS_EINVALPARAMS;
    }
    return Syscall_AsyncQueueWait(queue->Handle.ID, sequence, deadline);
}

oserr_t
OSAsyncQueueCancel(
    _In_ OSAsyncQueue_t*   queue,
    _In_ OSAsyncContext_t* context)
{
    if (queue == NULL || context == NULL) {
        return OS_EINVALPARAMS;
    }
    return Syscall_AsyncQueueCancel(queue->Handle.ID, context);
}

int
OSAsyncQueueDeliver(
    _In_ OSAsyncQueue_t* queue)
{
    OSAsyncCompletionRing_t* ring = queue->Ring;
    uint32_t                 readIndex;
    uint32_t                 writeIndex;
    int                      delivered = 0;

    // The kernel writes Capacity before the queue handle exists.
    if (ring->Capacity == 0) {
        return 0;
    }

    // WriteIndex is published after its entries (release), so reading it with
    // acquire makes every entry before it visible.
    readIndex  = atomic_load_explicit(&ring->ReadIndex, memory_order_relaxed);
    writeIndex = atomic_load_explicit(&ring->WriteIndex, memory_order_acquire);
    while (readIndex != writeIndex) {
        OSAsyncCompletion_t* entry   = &ring->Entries[readIndex % ring->Capacity];
        OSAsyncContext_t*    context = (OSAsyncContext_t*)(uintptr_t)entry->Cookie;

        // The cookie is the context address this process passed when the call
        // started. The context lives until its job has read the result.
        if (context != NULL) {
            __atomic_store_n(&context->ErrorCode, entry->Status, __ATOMIC_RELEASE);
            delivered++;
        }
        readIndex++;
    }

    // Publishing ReadIndex gives the entries back to the kernel. It must come
    // after the entries were read.
    atomic_store_explicit(&ring->ReadIndex, readIndex, memory_order_release);
    return delivered;
}
