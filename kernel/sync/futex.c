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
 *
 */

//#define __TRACE

#include <arch/irqstate.h>
#include <arch/thread.h>
#include <arch/utils.h>
#include <async_queue.h>
#include <component/cpu.h>
#include <ds/list.h>
#include <debug.h>
#include <os/barrier.h>
#include <futex.h>
#include <handles/global.h>
#include <heap.h>
#include <spinlock.h>
#include <memoryspace.h>
#include <scheduler.h>
#include <string.h>

#define FUTEX_HASHTABLE_CAPACITY 64

// Which waiters a wake may take from a futex queue.
enum __FutexWakeMode {
    // Blocked threads and asynchronous wait records, in queue order.
    __FUTEX_WAKE_ALL_WAITERS,
    // Blocked threads only. Records stay queued. Used where completing a record
    // could lead back into another wake (see async_queue.h).
    __FUTEX_WAKE_THREADS_ONLY
};

// Whether a blocked thread is still in the futex queue. This decides the result
// of its wait.
enum __FutexWaiterState {
    // In the queue. Only the thread itself or a waker may take it off.
    __FUTEX_WAITER_QUEUED,
    // A waker took it off the queue. The wake is spent on this thread.
    __FUTEX_WAITER_WOKEN
};

// The queue entry of one blocked thread. It is on the kernel stack of that thread,
// in __BlockOnFutex, and all cores can reach it there. It is only read and written
// with the futex lock held. Once a waker has set WOKEN and released the lock, the
// thread may return and the record is gone. ThreadId is only used for logging.
struct __FutexWaiter {
    element_t                Header;
    SchedulerObject_t*       SchedulerObject;
    uuid_t                   ThreadId;
    enum __FutexWaiterState  State;
};

// One per futex address and memory-space group. BlockQueue holds the records of
// blocked threads (struct __FutexWaiter, key 0) and AsyncWait_t records (key
// ASYNC_WAIT_ELEMENT_KEY). Waiters counts both. BlockQueue only changes with
// BlockQueueSyncObject held, which is called the futex lock in this file. The
// scheduler never touches the queue.
typedef struct FutexItem {
    element_t    Header;
    list_t       BlockQueue;
    Spinlock_t   BlockQueueSyncObject;
    _Atomic(int) Waiters;
    
    // Group identifier for private waiters; no additional reference is counted.
    uuid_t    GroupGlobalHandleID;
    uintptr_t FutexAddress;
} FutexItem_t;

// One per futex key
typedef struct FutexBucket {
    Spinlock_t SyncObject;
    list_t     Futexes;
} FutexBucket_t;

static FutexBucket_t FutexBuckets[FUTEX_HASHTABLE_CAPACITY] = { 0 };

static size_t
GetIntegerHash(
    _In_ size_t x)
{
#if __BITS == 32
    x = ((x >> 16) ^ x) * 0x45d9f3b;
    x = ((x >> 16) ^ x) * 0x45d9f3b;
    x = (x >> 16) ^ x;
#elif __BITS == 64
    x = (x ^ (x >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    x = (x ^ (x >> 27)) * UINT64_C(0x94d049bb133111eb);
    x = x ^ (x >> 31);
#endif
    return x;
}

static SchedulerObject_t*
SchedulerGetCurrentObject(
    _In_ uuid_t coreId)
{
    Thread_t* currentThread = CpuCoreCurrentThread(GetProcessorCore(coreId));
    if (!currentThread) {
        return NULL;
    }

    return ThreadSchedulerHandle(currentThread);
}

static FutexBucket_t*
__GetBucket(
    _In_ uintptr_t futexAddress)
{
    return &FutexBuckets[GetIntegerHash(futexAddress) & (FUTEX_HASHTABLE_CAPACITY - 1)];
}

// Must be called with the bucket lock held
static FutexItem_t*
FutexGetNode(
    _In_ FutexBucket_t* bucket,
    _In_ uintptr_t      futexAddress,
    _In_ uuid_t         groupGlobalHandleID)
{
    foreach(i, &bucket->Futexes) {
        FutexItem_t* Item = (FutexItem_t*)i->value;
        if (Item->FutexAddress == futexAddress &&
            Item->GroupGlobalHandleID == groupGlobalHandleID) {
            return Item;
        }
    }
    return NULL;
}

static FutexItem_t*
FutexGetNodeLocked(
    _In_ FutexBucket_t* bucket,
    _In_ uintptr_t      futexAddress,
    _In_ uuid_t         groupGlobalHandleID)
{
    FutexItem_t* item;

    SpinlockAcquireIrq(&bucket->SyncObject);
    item = FutexGetNode(bucket, futexAddress, groupGlobalHandleID);
    SpinlockReleaseIrq(&bucket->SyncObject);

    return item;
}

// Must be called with the bucket lock held
static FutexItem_t*
FutexCreateNode(
    _In_ FutexBucket_t* bucket,
    _In_ uintptr_t      futexAddress,
    _In_ uuid_t         groupGlobalHandleID)
{
    FutexItem_t* existing;
    FutexItem_t* item = (FutexItem_t*)kmalloc(sizeof(FutexItem_t));
    if (!item) {
        return NULL;
    }
    
    memset(item, 0, sizeof(FutexItem_t));
    ELEMENT_INIT(&item->Header, 0, item);
    list_construct(&item->BlockQueue);
    SpinlockConstruct(&item->BlockQueueSyncObject);
    item->FutexAddress        = futexAddress;
    item->GroupGlobalHandleID = groupGlobalHandleID;

    SpinlockAcquireIrq(&bucket->SyncObject);
    existing = FutexGetNode(bucket, futexAddress, groupGlobalHandleID);
    if (!existing) {
        list_append(&bucket->Futexes, &item->Header);
    }
    SpinlockReleaseIrq(&bucket->SyncObject);
    
    if (existing) {
        kfree(item);
        item = existing;
    }
    return item;
}

static void
FutexPerformOperation(
    _In_ _Atomic(int)* futex,
    _In_ int           futexOperation)
{
    int operation = (futexOperation >> 28) & 0xF;
    int value     = (futexOperation >> 12) & 0xFFF;
    
    switch (operation) {
        case FUTEX_OP_SET: {
            atomic_store(futex, value);
        } break;
        case FUTEX_OP_ADD: {
            (void)atomic_fetch_add(futex, value);
        } break;
        case FUTEX_OP_OR: {
            (void)atomic_fetch_or(futex, value);
        } break;
        case FUTEX_OP_ANDN: {
            (void)atomic_fetch_and(futex, ~value);
        } break;
        case FUTEX_OP_XOR: {
            (void)atomic_fetch_xor(futex, value);
        } break;
        
        default:
            break;
    }
}

static int
FutexCompareOperation(
    _In_ int InitialValue,
    _In_ int Operation)
{
    int Op  = (Operation >> 24) & 0xF;
    int Val = Operation & 0xFFF;
    
    switch (Op) {
        case FUTEX_OP_CMP_EQ: {
            if (InitialValue == Val) {
                return 1;
            }
        } break;
        case FUTEX_OP_CMP_NE: {
            if (InitialValue != Val) {
                return 1;
            }
        } break;
        case FUTEX_OP_CMP_LT: {
            if (InitialValue < Val) {
                return 1;
            }
        } break;
        case FUTEX_OP_CMP_LE: {
            if (InitialValue <= Val) {
                return 1;
            }
        } break;
        case FUTEX_OP_CMP_GT: {
            if (InitialValue > Val) {
                return 1;
            }
        } break;
        case FUTEX_OP_CMP_GE: {
            if (InitialValue >= Val) {
                return 1;
            }
        } break;
        
        default:
            break;
    }
    return 0;
}

void
FutexInitialize(void)
{
    for (int i = 0; i < FUTEX_HASHTABLE_CAPACITY; i++) {
        SpinlockConstruct(&FutexBuckets[i].SyncObject);
        list_construct(&FutexBuckets[i].Futexes);
    }
}

// Finds the futex key for an address. A private futex is keyed by its virtual
// address and the caller's memory group. A shared futex is keyed by its
// physical address, so every mapping of the same page reaches the same futex.
static oserr_t
__GetFutexKey(
    _In_  _Atomic(int)* futex,
    _In_  int           flags,
    _Out_ uintptr_t*    addressOut,
    _Out_ uuid_t*       groupOut)
{
    if (flags & FUTEX_FLAG_PRIVATE) {
        *groupOut   = GetCurrentMemorySpace()->GroupGlobalHandleID;
        *addressOut = (uintptr_t)futex;
        return OS_EOK;
    }

    *groupOut = UUID_INVALID;
    if (GetMemorySpaceMapping(GetCurrentMemorySpace(), (uintptr_t)futex, 1, addressOut) != OS_EOK) {
        return OS_ENOENT;
    }
    return OS_EOK;
}

// Ends the wait of the calling thread, after it was made ready again by a waker,
// its deadline or a signal. Returns OS_EOK if a waker took the thread off the futex
// queue. That wake is spent on this thread, so it must be reported even if the
// deadline passed as well. Otherwise the thread takes itself off the queue, and the
// scheduler knows why the wait ended.
static oserr_t
__EndWait(
    _In_ FutexItem_t*          futexItem,
    _In_ struct __FutexWaiter* waiter)
{
    oserr_t status = OS_EOK;

    SpinlockAcquireIrq(&futexItem->BlockQueueSyncObject);
    if (waiter->State == __FUTEX_WAITER_QUEUED) {
        status = SchedulerGetTimeoutReason();
        if (list_remove(&futexItem->BlockQueue, &waiter->Header)) {
            ERROR("__EndWait: thread %u was not in the queue of futex 0x%" PRIxIN,
                  waiter->ThreadId, futexItem->FutexAddress);
        }
    }
    SpinlockReleaseIrq(&futexItem->BlockQueueSyncObject);
    return status;
}

// Blocks the calling thread on futexItem until it is woken, its deadline passes or
// a signal arrives. Called with the futex lock held and interrupts off. Releases
// the lock and restores irqState.
//
// The order is: queue the thread, release the lock, perform the wake operation of
// FUTEX_FLAG_OP, yield, and take the thread off the queue if no waker did.
//
// This is a function of its own, and never inlined, because ThreadFork copies the
// stack of FutexWait. The record must belong to the thread that blocks, so it may
// not exist on a stack that is copied, and no address of it may be computed before
// the copy is made.
static __attribute__((noinline)) oserr_t
__BlockOnFutex(
    _In_ FutexItem_t*   futexItem,
    _In_ int            flags,
    _In_ _Atomic(int)*  futex2,
    _In_ int            count,
    _In_ int            operation,
    _In_ OSTimestamp_t* deadline,
    _In_ irqstate_t     irqState)
{
    struct __FutexWaiter waiter;
    oserr_t              oserr;

    // The scheduler gets no queue, so a timeout or a signal leaves the futex queue
    // alone.
    oserr = SchedulerBlock(NULL, deadline);
    if (oserr != OS_EOK) {
        SpinlockReleaseIrq(&futexItem->BlockQueueSyncObject);
        ArchIrqStateRestore(irqState);
        ERROR("__BlockOnFutex: failed to block on futex 0x%" PRIxIN ": %u",
              futexItem->FutexAddress, oserr);
        return oserr;
    }

    ELEMENT_INIT(&waiter.Header, 0, &waiter);
    waiter.SchedulerObject = SchedulerGetCurrentObject(ArchGetProcessorCoreId());
    waiter.ThreadId        = ThreadCurrentHandle();
    waiter.State           = __FUTEX_WAITER_QUEUED;
    list_append(&futexItem->BlockQueue, &waiter.Header);
    SpinlockReleaseIrq(&futexItem->BlockQueueSyncObject);

    if (flags & FUTEX_FLAG_OP) {
        FutexPerformOperation(futex2, operation);
        FutexWake(futex2, count, flags);
    }
    ArchIrqStateRestore(irqState);
    ArchThreadYield();
    return __EndWait(futexItem, &waiter);
}

oserr_t
FutexWait(
    _In_ OSAsyncContext_t* asyncContext,
    _In_ _Atomic(int)*     futex,
    _In_ int               expectedValue,
    _In_ int               flags,
    _In_ _Atomic(int)*     futex2,
    _In_ int               count,
    _In_ int               operation,
    _In_ OSTimestamp_t*    deadline)
{
    uuid_t         groupGlobalHandleID;
    FutexBucket_t* futexBucket;
    FutexItem_t*   futexItem;
    uintptr_t      futexAddress;
    irqstate_t     irqState;
    oserr_t        oserr;
    TRACE("FutexWait(async=%i, futex=0x%llx, deadline=%llu:%li)",
          asyncContext != NULL, futex,
          deadline != NULL ? deadline->Seconds : 0,
          deadline != NULL ? deadline->Nanoseconds : 0);
    
    if (!SchedulerGetCurrentObject(ArchGetProcessorCoreId())) {
        // This is called by the ACPICA implemention indirectly through the Semaphore
        // implementation, which occurs during boot up of cores before a scheduler is running.
        // In this case we want the semaphore to act like a spinlock, which it will if we just
        // return anything else than OsTimeout.
        return OS_ENOTSUPPORTED;
    }
    
    oserr = __GetFutexKey(futex, flags, &futexAddress, &groupGlobalHandleID);
    if (oserr != OS_EOK) {
        return oserr;
    }

    futexBucket = __GetBucket(futexAddress);
    
    // Disable interrupts here to gain safe passage, as we don't want to be
    // interrupted in this 'atomic' action. However, when competing with other
    // cpus here, we must take care to flush any changes and reload any changes
    irqState = ArchIrqStateDisable();

    futexItem = FutexGetNodeLocked(futexBucket, futexAddress, groupGlobalHandleID);
    if (!futexItem) {
        futexItem = FutexCreateNode(futexBucket, futexAddress, groupGlobalHandleID);
        if (!futexItem) {
            ArchIrqStateRestore(irqState);
            return OS_EOOM;
        }
    }

    (void)atomic_fetch_add(&futexItem->Waiters, 1);
CheckValue:
    // A remote wake must not pass between the value check and publication of
    // our waiter. Disabling local IRQs alone does not close this SMP race.
    SpinlockAcquireIrq(&futexItem->BlockQueueSyncObject);
    if (atomic_load(futex) != expectedValue) {
        SpinlockReleaseIrq(&futexItem->BlockQueueSyncObject);
        (void)atomic_fetch_sub(&futexItem->Waiters, 1);
        ArchIrqStateRestore(irqState);
        return OS_EINTERRUPTED;
    }

    // Are we running in a supported async syscall context? Then we can fork
    // the thread that were supposed to wait.
    if (asyncContext != NULL) {
        // Fork may switch threads; the child rechecks under the lock below.
        SpinlockReleaseIrq(&futexItem->BlockQueueSyncObject);
        oserr = ThreadFork(asyncContext);
        if (oserr != OS_EFORKED) {
            // A failed fork has no child to complete the asynchronous wait.
            if (oserr != OS_EOK) {
                (void)atomic_fetch_sub(&futexItem->Waiters, 1);
                ArchIrqStateRestore(irqState);
                return oserr;
            }
            // Only a successful fork lets the parent await a child completion.
            ArchIrqStateRestore(irqState);
            return OS_EFORKED;
        }

        // If fork returned OS_EFORKED then continue operation, but we *MUST* perform an
        // additional value check here, as we've done a thread switch at this point. Make sure
        // we don't end up in a fork loop, so NULL the asyncContext
        asyncContext = NULL;
        goto CheckValue;
    }

    oserr = __BlockOnFutex(
        futexItem,
        flags,
        futex2,
        count,
        operation,
        deadline,
        irqState
    );
    (void)atomic_fetch_sub(&futexItem->Waiters, 1);
    return oserr;
}

oserr_t
FutexWaitAsync(
    _In_ OSAsyncContext_t* asyncContext,
    _In_ _Atomic(int)*     futex,
    _In_ int               expectedValue,
    _In_ int               flags)
{
    uuid_t         groupGlobalHandleID;
    FutexBucket_t* futexBucket;
    FutexItem_t*   futexItem;
    AsyncWait_t*   wait;
    uintptr_t      futexAddress;
    uuid_t         queueHandle;
    oserr_t        oserr;
    TRACE("FutexWaitAsync(futex=0x%" PRIxIN ", expected=%i)", futex, expectedValue);

    if (asyncContext == NULL || futex == NULL) {
        return OS_EINVALPARAMS;
    }

    // The scheduler's notification handle must be an asynchronous queue with
    // room for one more result. Otherwise the caller waits in a forked thread.
    oserr = AsyncQueueReserve(
        asyncContext->NotificationHandle,
        (uint64_t)(uintptr_t)asyncContext,
        &wait
    );
    if (oserr != OS_EOK) {
        TRACE("FutexWaitAsync: no record for handle %u: %u", asyncContext->NotificationHandle, oserr);
        return OS_ENOTSUPPORTED;
    }

    oserr = __GetFutexKey(futex, flags, &futexAddress, &groupGlobalHandleID);
    if (oserr != OS_EOK) {
        AsyncQueueReservationCancel(wait);
        return oserr;
    }

    futexBucket = __GetBucket(futexAddress);
    futexItem = FutexGetNodeLocked(futexBucket, futexAddress, groupGlobalHandleID);
    if (futexItem == NULL) {
        futexItem = FutexCreateNode(futexBucket, futexAddress, groupGlobalHandleID);
        if (futexItem == NULL) {
            AsyncQueueReservationCancel(wait);
            return OS_EOOM;
        }
    }

    // Check the value and link the record under the futex lock, so a wake
    // from another core cannot pass between the two.
    SpinlockAcquireIrq(&futexItem->BlockQueueSyncObject);
    if (atomic_load(futex) != expectedValue) {
        SpinlockReleaseIrq(&futexItem->BlockQueueSyncObject);
        AsyncQueueReservationCancel(wait);
        return OS_EINTERRUPTED;
    }

    atomic_store(&wait->FutexItem, futexItem);
    ELEMENT_INIT(&wait->Header, ASYNC_WAIT_ELEMENT_KEY, wait);
    list_append(&futexItem->BlockQueue, &wait->Header);
    (void)atomic_fetch_add(&futexItem->Waiters, 1);
    queueHandle = AsyncQueueReservationLinked(wait);
    SpinlockReleaseIrq(&futexItem->BlockQueueSyncObject);

    // A wake may already have completed and reused the record. Only the handle
    // value is used from here on.
    ReleaseGlobalHandle(queueHandle);
    return OS_EFORKED;
}

// Checks that a record is still queued on futexItem. Called with that futex's
// lock held, where such a record cannot change. A record that was woken may
// already be reused for another wait on another futex, so its Cookie may only
// be read after this returns true.
static bool
__IsAsyncWaitQueued(
    _In_ FutexItem_t* futexItem,
    _In_ AsyncWait_t* wait)
{
    return atomic_load(&wait->State) == AsyncWaitState_QUEUED &&
           atomic_load(&wait->FutexItem) == futexItem;
}

void
FutexCancelAsyncWait(
    _In_ AsyncWait_t* wait)
{
    FutexItem_t* futexItem = atomic_load(&wait->FutexItem);

    if (futexItem == NULL) {
        return;
    }

    // The queue destructor calls this, so no reservation can reuse the record
    // meanwhile. A wake that already took the record has also freed it.
    SpinlockAcquireIrq(&futexItem->BlockQueueSyncObject);
    if (__IsAsyncWaitQueued(futexItem, wait)) {
        (void)list_remove(&futexItem->BlockQueue, &wait->Header);
        (void)atomic_fetch_sub(&futexItem->Waiters, 1);
        AsyncQueueForget(wait);
    }
    SpinlockReleaseIrq(&futexItem->BlockQueueSyncObject);
}

oserr_t
FutexCompleteAsyncWait(
    _In_ AsyncWait_t* wait,
    _In_ uint64_t     cookie,
    _In_ oserr_t      status)
{
    FutexItem_t*       futexItem = atomic_load(&wait->FutexItem);
    struct AsyncQueue* completedQueue = NULL;

    if (futexItem == NULL) {
        return OS_ENOENT;
    }

    // Complete under the futex lock, like a wake does, so the queue destructor
    // can wait for it (see async_queue.c).
    SpinlockAcquireIrq(&futexItem->BlockQueueSyncObject);
    if (__IsAsyncWaitQueued(futexItem, wait) && wait->Cookie == cookie) {
        (void)list_remove(&futexItem->BlockQueue, &wait->Header);
        (void)atomic_fetch_sub(&futexItem->Waiters, 1);
        completedQueue = AsyncQueueComplete(wait, status);
    }
    SpinlockReleaseIrq(&futexItem->BlockQueueSyncObject);

    if (completedQueue == NULL) {
        return OS_ENOENT;
    }
    AsyncQueueWakeWaiters(completedQueue);
    return OS_EOK;
}

// Removes the first waiter the mode allows from the futex queue. Called with
// the futex lock held. Returns NULL when there is no such waiter.
static element_t*
__TakeWaiter(
    _In_ FutexItem_t*         futexItem,
    _In_ enum __FutexWakeMode mode)
{
    element_t* waiter = NULL;

    if (mode == __FUTEX_WAKE_ALL_WAITERS) {
        waiter = list_front(&futexItem->BlockQueue);
    } else {
        foreach(i, &futexItem->BlockQueue) {
            if (i->key != ASYNC_WAIT_ELEMENT_KEY) {
                waiter = i;
                break;
            }
        }
    }

    if (waiter == NULL) {
        return NULL;
    }

    // The queue only changes under the futex lock, so a waiter that was found
    // above is still there. A failure means that the queue is damaged.
    if (list_remove(&futexItem->BlockQueue, waiter)) {
        ERROR("__TakeWaiter: waiter 0x%" PRIxIN " was not in the queue of futex 0x%" PRIxIN,
              (uintptr_t)waiter, futexItem->FutexAddress);
        return NULL;
    }
    return waiter;
}

// Wakes up to count waiters. Each one is handled in two steps:
//
// 1. With the futex lock held it is taken off the queue. A thread is marked WOKEN
//    and made ready in the scheduler. The two belong together. If the lock were
//    released in between, the thread could time out, return and block somewhere
//    else, and this wake would end that later wait.
// 2. Without the lock the thread is sent to its core. This can switch threads, so
//    no spinlock may be held. The record of the thread may be gone by now, but the
//    scheduler object is valid, as the thread cannot run before it is sent.
//
// A thread whose deadline passed or that got a signal is already ready, so step 2 is
// left out. It still counts, because its wait returns OS_EOK (see __EndWait). The
// loop ends only at count or when no waiter is left.
static oserr_t
__FutexWake(
    _In_ _Atomic(int)*        futex,
    _In_ int                  count,
    _In_ int                  flags,
    _In_ enum __FutexWakeMode mode)
{
    uuid_t         groupGlobalHandleID;
    FutexBucket_t* bucket;
    FutexItem_t*   futexItem;
    oserr_t        status = OS_ENOENT;
    oserr_t        firstError = OS_EOK;
    uintptr_t      futexAddress;
    int            waiterCount;
    int            i;

    if (__GetFutexKey(futex, flags, &futexAddress, &groupGlobalHandleID) != OS_EOK) {
        return OS_ENOENT;
    }

    bucket = __GetBucket(futexAddress);
    futexItem = FutexGetNodeLocked(bucket, futexAddress, groupGlobalHandleID);
    if (!futexItem) {
        return OS_ENOENT;
    }
    
    waiterCount = atomic_load(&futexItem->Waiters);
    
WakeWaiters:
    for (i = 0; i < count; i++) {
        element_t*                element;
        struct AsyncQueue*        completedQueue = NULL;
        SchedulerObject_t*        schedulerObject = NULL;
        uuid_t                    threadId = UUID_INVALID;
        enum SchedulerReadyResult readyResult = SchedulerReadyResult_NOT_BLOCKED;
        oserr_t                   sendStatus;

        SpinlockAcquireIrq(&futexItem->BlockQueueSyncObject);
        element = __TakeWaiter(futexItem, mode);

        // A record is completed while the futex lock is still held. This is
        // what lets the queue destructor wait for it (see async_queue.c).
        if (element != NULL && element->key == ASYNC_WAIT_ELEMENT_KEY) {
            (void)atomic_fetch_sub(&futexItem->Waiters, 1);
            completedQueue = AsyncQueueComplete(element->value, OS_EOK);
        } else if (element != NULL) {
            struct __FutexWaiter* waiter = element->value;

            waiter->State   = __FUTEX_WAITER_WOKEN;
            schedulerObject = waiter->SchedulerObject;
            threadId        = waiter->ThreadId;
            readyResult     = SchedulerMakeReady(schedulerObject);
        }
        SpinlockReleaseIrq(&futexItem->BlockQueueSyncObject);

        if (element == NULL) {
            break;
        }
        status = OS_EOK;

        if (completedQueue != NULL) {
            AsyncQueueWakeWaiters(completedQueue);
            continue;
        }

        if (readyResult != SchedulerReadyResult_SEND_NEEDED) {
            continue;
        }

        // The thread can run and end from here on, also when the send fails. So the
        // log line uses the ID that was copied under the lock.
        sendStatus = SchedulerSendReadyObject(schedulerObject);
        if (sendStatus != OS_EOK) {
            ERROR("__FutexWake: failed to send thread %u to its core: %u", threadId, sendStatus);
            if (firstError == OS_EOK) {
                firstError = sendStatus;
            }
        }
    }
    
    // Handle possible race-condition between wait/wake
    if (!waiterCount && atomic_load(&futexItem->Waiters) != 0) {
        waiterCount = 1; // Only do this once!
        goto WakeWaiters;
    }
    return (firstError != OS_EOK) ? firstError : status;
}

oserr_t
FutexWake(
    _In_ _Atomic(int)* Futex,
    _In_ int           Count,
    _In_ int           Flags)
{
    return __FutexWake(Futex, Count, Flags, __FUTEX_WAKE_ALL_WAITERS);
}

oserr_t
FutexWakeThreads(
    _In_ _Atomic(int)* futex,
    _In_ int           count,
    _In_ int           flags)
{
    return __FutexWake(futex, count, flags, __FUTEX_WAKE_THREADS_ONLY);
}

oserr_t
FutexWakeOperation(
    _In_ _Atomic(int)* Futex,
    _In_ int           Count,
    _In_ _Atomic(int)* Futex2,
    _In_ int           Count2,
    _In_ int           Operation,
    _In_ int           Flags)
{
    oserr_t oserr;
    int     initialValue;

    initialValue = atomic_load(Futex);
    FutexPerformOperation(Futex2, Operation);
    oserr = FutexWake(Futex, Count, Flags);
    if (FutexCompareOperation(initialValue, Operation)) {
        oserr = FutexWake(Futex2, Count2, Flags);
    }
    return oserr;
}
