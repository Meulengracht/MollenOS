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
 * Asynchronous queue. The calling rules and lock order are in async_queue.h.
 *
 * Ring space:
 * Every reserved or queued record will write exactly one ring entry. A record
 * is only reserved while (unread entries + reserved records) < Capacity, so the
 * kernel never writes over an entry the scheduler has not read yet. The unread
 * count comes from the ReadIndex in shared memory, which userspace can change.
 * A value that makes no sense is treated as a full ring. That only stops new
 * records for this queue (callers then use a forked thread instead), and the
 * kernel only ever writes inside the ring.
 *
 * Lifetime:
 * A reservation holds a reference to the queue handle until the record is
 * linked, so the queue cannot be destroyed while a record is being set up.
 * A queued record holds no reference. The destructor removes every queued
 * record from its futex. A completion that already removed its record raises
 * PendingWakes until it has woken the waiting threads, and the destructor
 * waits for PendingWakes to drop to zero before freeing the queue.
 *
 * Order rule: a completion raises PendingWakes before it marks its record
 * FREE. The destructor reads the record states without the queue lock. A
 * record it sees as QUEUED makes it take the futex lock, which waits for the
 * completion. A record it sees as FREE already has PendingWakes raised. With
 * the opposite order, the destructor could see a FREE record and a zero
 * PendingWakes, free the queue, and the completion would then wake threads
 * through freed memory.
 */

#define __MODULE "async_queue"
//#define __TRACE

#include <arch/thread.h>
#include <async_queue.h>
#include <debug.h>
#include <futex.h>
#include <handles/global.h>
#include <handles/handle.h>
#include <heap.h>
#include <limits.h>
#include <shm/shm.h>
#include <spinlock.h>
#include <string.h>

/**
 * @brief Kernel side of an asynchronous queue.
 * Ring is the kernel mapping of the SHM_ASYNC buffer named by BufferHandle.
 * Capacity and WriteIndex are the kernel's own copies, and the values in the
 * ring are never read back. ReservedCount counts records that are reserved or
 * queued. Lock protects WriteIndex, ReservedCount, FreeWaits, record states
 * and the ring entries. PendingWakes counts completions that have written
 * their result but have not yet woken the threads sleeping on Sequence. It is
 * raised in AsyncQueueComplete before the record is freed, and lowered at the
 * end of AsyncQueueWakeWaiters.
 */
struct AsyncQueue {
    uuid_t                   Handle;
    uuid_t                   BufferHandle;
    OSAsyncCompletionRing_t* Ring;
    uint32_t                 Capacity;
    uint32_t                 WriteIndex;
    uint32_t                 ReservedCount;
    Spinlock_t               Lock;
    _Atomic(int)             PendingWakes;
    AsyncWait_t*             FreeWaits;
    AsyncWait_t              Waits[];
};

// Returns how many ring entries the scheduler has not read yet. Called with
// the queue lock held. A ReadIndex ahead of WriteIndex, or too far behind it,
// can only come from userspace changing it, and counts as a full ring.
static uint32_t
__UnreadEntries(
    _In_ struct AsyncQueue* queue)
{
    uint32_t readIndex = atomic_load_explicit(&queue->Ring->ReadIndex, memory_order_acquire);
    uint32_t unread    = queue->WriteIndex - readIndex;

    if (unread > queue->Capacity) {
        return queue->Capacity;
    }
    return unread;
}

// Puts a record back on the free list. Called with the queue lock held.
static void
__FreeWait(
    _In_ struct AsyncQueue* queue,
    _In_ AsyncWait_t*       wait)
{
    // FutexItem is left as it is. The queue destructor may read it without
    // the queue lock, and futex items are never freed.
    atomic_store(&wait->State, AsyncWaitState_FREE);
    wait->Cookie    = 0;
    wait->NextFree  = queue->FreeWaits;
    queue->FreeWaits = wait;
    queue->ReservedCount--;
}

static void
__WakeSequence(
    _In_ struct AsyncQueue* queue)
{
    oserr_t status;

    // Sequence lives in a global kernel mapping, so it is a shared (not
    // private) futex. Only threads are woken. A record on this futex would
    // complete into a queue and wake another Sequence from inside this call.
    status = FutexWakeThreads(&queue->Ring->Sequence, INT_MAX, 0);
    if (status != OS_EOK && status != OS_ENOENT) {
        ERROR("__WakeSequence: queue %u wake failed: %u", queue->Handle, status);
    }
}

static void
__AsyncQueueDestroy(
    _In_ void* resource)
{
    struct AsyncQueue* queue = resource;
    uint32_t           i;

    TRACE("__AsyncQueueDestroy(handle=%u)", queue->Handle);

    // No reservation can exist here, because a reservation holds a reference.
    // Remove every record that still waits on a futex. FutexCancelAsyncWait
    // takes the futex lock, so a FutexWake that is completing the record right
    // now finishes before the record is checked.
    for (i = 0; i < queue->Capacity; i++) {
        if (atomic_load(&queue->Waits[i].State) == AsyncWaitState_QUEUED) {
            FutexCancelAsyncWait(&queue->Waits[i]);
        }
    }

    // A completion that removed its record before the loop above may still be
    // waking the threads on Sequence. Those threads hold queue references, so
    // there are none left, but the wake itself still reads the ring mapping.
    // Such a completion raised PendingWakes before it freed its record.
    while (atomic_load(&queue->PendingWakes) != 0) {
        ArchThreadYield();
    }

    ReleaseGlobalHandle(queue->BufferHandle);
    kfree(queue);
}

oserr_t
AsyncQueueCreate(
    _In_  uuid_t  shmHandle,
    _Out_ uuid_t* handleOut)
{
    struct AsyncQueue*       queue;
    OSAsyncCompletionRing_t* ring;
    size_t                   length;
    size_t                   entries;
    size_t                   capacity;
    oserr_t                  status;
    uint32_t                 i;

    if (handleOut == NULL) {
        return OS_EINVALPARAMS;
    }

    status = SHMAcquireAsyncBufferReference(shmHandle, (void**)&ring, &length);
    if (status != OS_EOK) {
        ERROR("AsyncQueueCreate: buffer %u is not usable: %u", shmHandle, status);
        return status;
    }

    // The ring needs its header and room for at least one entry.
    if (length < sizeof(OSAsyncCompletionRing_t) + sizeof(OSAsyncCompletion_t)) {
        ERROR("AsyncQueueCreate: buffer %u of %zu bytes is too small", shmHandle, length);
        ReleaseGlobalHandle(shmHandle);
        return OS_EINVALPARAMS;
    }

    // The ring indexes wrap at 2^32, so the capacity must be a power of two.
    // Then index % Capacity stays continuous across that wrap, and two unread
    // indexes never share an entry. Use the largest power of two that fits.
    entries = (length - sizeof(OSAsyncCompletionRing_t)) / sizeof(OSAsyncCompletion_t);
    capacity = 1;
    while (capacity * 2 <= entries && capacity * 2 <= ASYNC_QUEUE_MAX_CAPACITY) {
        capacity *= 2;
    }

    queue = kmalloc(sizeof(struct AsyncQueue) + (capacity * sizeof(AsyncWait_t)));
    if (queue == NULL) {
        ERROR("AsyncQueueCreate: no memory for %zu records", capacity);
        ReleaseGlobalHandle(shmHandle);
        return OS_EOOM;
    }
    memset(queue, 0, sizeof(struct AsyncQueue) + (capacity * sizeof(AsyncWait_t)));

    SpinlockConstruct(&queue->Lock);
    queue->BufferHandle = shmHandle;
    queue->Ring         = ring;
    queue->Capacity     = (uint32_t)capacity;
    for (i = 0; i < queue->Capacity; i++) {
        queue->Waits[i].Queue    = queue;
        queue->Waits[i].NextFree = queue->FreeWaits;
        queue->FreeWaits = &queue->Waits[i];
    }

    // Reset the ring before the handle exists, so the scheduler never reads
    // an entry the kernel did not write.
    atomic_store(&ring->WriteIndex, 0);
    atomic_store(&ring->ReadIndex, 0);
    atomic_store(&ring->Sequence, 0);
    ring->Capacity = queue->Capacity;

    queue->Handle = CreateHandle(
        HandleTypeAsyncQueue,
        NULL,
        __AsyncQueueDestroy,
        queue
    );
    if (queue->Handle == UUID_INVALID) {
        ERROR("AsyncQueueCreate: failed to create the queue handle");
        ReleaseGlobalHandle(shmHandle);
        kfree(queue);
        return OS_EOOM;
    }

    TRACE("AsyncQueueCreate: handle %u, buffer %u, capacity %u",
          queue->Handle, shmHandle, queue->Capacity);
    *handleOut = queue->Handle;
    return OS_EOK;
}

oserr_t
AsyncQueueWait(
    _In_ uuid_t         handle,
    _In_ int            expectedSequence,
    _In_ OSTimestamp_t* deadline)
{
    struct AsyncQueue* queue;
    oserr_t            status;

    status = AcquireHandleReference(handle, HandleTypeAsyncQueue, (void**)&queue);
    if (status != OS_EOK) {
        return status;
    }

    // The reference keeps the ring mapping valid while this thread sleeps.
    status = FutexWait(
        NULL,
        &queue->Ring->Sequence,
        expectedSequence,
        0,
        NULL,
        0,
        0,
        deadline
    );
    ReleaseGlobalHandle(handle);
    return status;
}

oserr_t
AsyncQueueCancel(
    _In_ uuid_t   handle,
    _In_ uint64_t cookie)
{
    struct AsyncQueue* queue;
    AsyncWait_t*       wait = NULL;
    oserr_t            status;
    uint32_t           i;

    status = AcquireHandleReference(handle, HandleTypeAsyncQueue, (void**)&queue);
    if (status != OS_EOK) {
        return status;
    }

    // Find the record under the queue lock, where Cookie is written. The
    // futex lock comes before the queue lock, so the record is ended after
    // this lock is dropped. FutexCompleteAsyncWait checks it again there.
    SpinlockAcquireIrq(&queue->Lock);
    for (i = 0; i < queue->Capacity; i++) {
        if (atomic_load(&queue->Waits[i].State) == AsyncWaitState_QUEUED &&
            queue->Waits[i].Cookie == cookie) {
            wait = &queue->Waits[i];
            break;
        }
    }
    SpinlockReleaseIrq(&queue->Lock);

    // The reference keeps the queue allocated until the record is ended.
    status = OS_ENOENT;
    if (wait != NULL) {
        status = FutexCompleteAsyncWait(wait, cookie, OS_ETIMEOUT);
    }
    ReleaseGlobalHandle(handle);
    TRACE("AsyncQueueCancel: queue %u, cookie 0x%llx: %u", handle, cookie, status);
    return status;
}

oserr_t
AsyncQueueSignal(
    _In_ uuid_t handle)
{
    struct AsyncQueue* queue;
    oserr_t            status;

    status = AcquireGlobalHandle(handle, HandleTypeAsyncQueue, (void**)&queue);
    if (status != OS_EOK) {
        return status;
    }

    atomic_fetch_add(&queue->Ring->Sequence, 1);
    __WakeSequence(queue);
    ReleaseGlobalHandle(handle);
    return OS_EOK;
}

oserr_t
AsyncQueueReserve(
    _In_  uuid_t        handle,
    _In_  uint64_t      cookie,
    _Out_ AsyncWait_t** waitOut)
{
    struct AsyncQueue* queue;
    AsyncWait_t*       wait = NULL;
    oserr_t            status;

    if (waitOut == NULL) {
        return OS_EINVALPARAMS;
    }

    status = AcquireHandleReference(handle, HandleTypeAsyncQueue, (void**)&queue);
    if (status != OS_EOK) {
        return status;
    }

    SpinlockAcquireIrq(&queue->Lock);
    if (queue->ReservedCount + __UnreadEntries(queue) < queue->Capacity && queue->FreeWaits != NULL) {
        wait = queue->FreeWaits;
        queue->FreeWaits = wait->NextFree;
        queue->ReservedCount++;
        wait->NextFree = NULL;
        wait->Cookie   = cookie;
        atomic_store(&wait->State, AsyncWaitState_RESERVED);
    }
    SpinlockReleaseIrq(&queue->Lock);

    if (wait == NULL) {
        TRACE("AsyncQueueReserve: queue %u has no room", handle);
        ReleaseGlobalHandle(handle);
        return OS_EBUSY;
    }

    *waitOut = wait;
    return OS_EOK;
}

uuid_t
AsyncQueueReservationLinked(
    _In_ AsyncWait_t* wait)
{
    atomic_store(&wait->State, AsyncWaitState_QUEUED);
    return wait->Queue->Handle;
}

void
AsyncQueueReservationCancel(
    _In_ AsyncWait_t* wait)
{
    struct AsyncQueue* queue = wait->Queue;

    SpinlockAcquireIrq(&queue->Lock);
    __FreeWait(queue, wait);
    SpinlockReleaseIrq(&queue->Lock);
    ReleaseGlobalHandle(queue->Handle);
}

struct AsyncQueue*
AsyncQueueComplete(
    _In_ AsyncWait_t* wait,
    _In_ oserr_t      status)
{
    struct AsyncQueue*   queue = wait->Queue;
    OSAsyncCompletion_t* entry;

    SpinlockAcquireIrq(&queue->Lock);

    // The reservation rule guarantees this slot holds no unread entry. The
    // entry is written before WriteIndex is published (release), so a reader
    // that sees the new WriteIndex also sees the entry.
    entry = &queue->Ring->Entries[queue->WriteIndex % queue->Capacity];
    entry->Cookie   = wait->Cookie;
    entry->Status   = status;
    entry->Reserved = 0;
    queue->WriteIndex++;
    atomic_store_explicit(&queue->Ring->WriteIndex, queue->WriteIndex, memory_order_release);
    atomic_fetch_add(&queue->Ring->Sequence, 1);

    // Raise PendingWakes before the record is freed. The destructor treats a
    // FREE record as finished, so the count must already cover this completion
    // when the record turns FREE (see Lifetime at the top of this file).
    atomic_fetch_add(&queue->PendingWakes, 1);
    __FreeWait(queue, wait);
    SpinlockReleaseIrq(&queue->Lock);
    return queue;
}

void
AsyncQueueWakeWaiters(
    _In_ struct AsyncQueue* queue)
{
    __WakeSequence(queue);
    atomic_fetch_sub(&queue->PendingWakes, 1);
}

void
AsyncQueueForget(
    _In_ AsyncWait_t* wait)
{
    struct AsyncQueue* queue = wait->Queue;

    SpinlockAcquireIrq(&queue->Lock);
    __FreeWait(queue, wait);
    SpinlockReleaseIrq(&queue->Lock);
}
