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
 *
 * Synchronization (Mutex)
 * - Hybrid mutex implementation. Contains a spinlock that serves
 *   as the locking primitive, with extended block capabilities.
 */
#define __MODULE "MUTX"

#include <arch/interrupts.h>
#include <assert.h>
#include <handles/handle.h>
#include <machine.h>
#include <mutex.h>
#include <scheduler.h>
#include <arch/thread.h>

// Internal, very private definitions
#define MUTEX_FLAG_INVALID 0x1000
#define MUTEX_FLAG_PENDING 0x2000

#define MUTEX_SPINS 100

static inline int __HasFlags(Mutex_t* mutex, unsigned int flags)
{
    return (atomic_load(&mutex->Flags) & flags) == flags;
}

static inline void __ClearFlags(Mutex_t* mutex, unsigned int flags)
{
    (void)atomic_fetch_xor(&mutex->Flags, flags);
}

static inline void __SetFlags(Mutex_t* mutex, unsigned int flags)
{
    (void)atomic_fetch_or(&mutex->Flags, flags);
}

// Try performing a quick lock of the mutex by using cmpxchg
static oserr_t
__TryQuickLock(
        _In_  Mutex_t* mutex,
        _Out_ uuid_t*  ownerOut)
{
    uuid_t currentThread = ThreadCurrentHandle();
    uuid_t free          = UUID_INVALID;
    int    status        = atomic_compare_exchange_strong(&mutex->Owner, &free, currentThread);
    if (!status) {
        if (free == currentThread) {
            assert(__HasFlags(mutex, MUTEX_FLAG_RECURSIVE));
            mutex->ReferenceCount++;
            return OS_EOK;
        }
        *ownerOut = free;
        return OS_EBUSY;
    }

    mutex->ReferenceCount = 1;
    return OS_EOK;
}

// On multicore systems the lock might be released rather quickly,
// so we perform a number of initial spins before going to sleep,
// and only in the case that there are no sleepers && locked
static oserr_t __TrySpinOnOwner(Mutex_t* mutex, uuid_t owner)
{
    uuid_t currentOwner = owner;

    if (atomic_load(&GetMachine()->NumberOfActiveCores) > 1) {
        // Do not look up the owner through the handle table. The caller may
        // already hold that table's lock (for example during a heap allocation).
        // A bounded speculative spin is safe even if the owner is not running.
        for (int i = 0; i < MUTEX_SPINS && currentOwner == owner; i++) {
            if (__TryQuickLock(mutex, &currentOwner) == OS_EOK) {
                return OS_EOK;
            }
        }
    }
    return OS_EUNKNOWN;
}

static oserr_t
__SlowLock(
        _In_ Mutex_t*       mutex,
        _In_ OSTimestamp_t* deadline)
{
    irqstate_t intStatus;
    uuid_t     owner;
    oserr_t    oserr;

    // TODO: Detect mutex locking during IRQs

    // Disable interrupts and try to acquire the lock or wait for the lock
    // to unlock if it's held on another CPU - however we only wait for a brief period
    intStatus = InterruptDisable();
    if (__TryQuickLock(mutex, &owner) == OS_EOK ||
        __TrySpinOnOwner(mutex, owner) == OS_EOK) {
        InterruptRestoreState(intStatus);
        return OS_EOK;
    }

    // After we acquire the lock we want to make sure that we still cant
    // get the lock before adding us to the queue
    SpinlockAcquire(&mutex->Lock);
    if (__TryQuickLock(mutex, &owner) == OS_EOK) {
        goto exit;
    }

    for (;;) {
        // Waking the last waiter clears this flag. Set it again if another
        // thread took the mutex before this waiter could lock it.
        __SetFlags(mutex, MUTEX_FLAG_PENDING);

        // MutexUnlock frees the mutex first and then reads the flag. If it read
        // the flag before we set it, it wakes nobody. Try the lock once more now
        // that the flag is set, or this thread could sleep on a free mutex.
        if (__TryQuickLock(mutex, &owner) == OS_EOK) {
            // Nobody else waits, so no unlock would clear the flag. It would
            // only send every later unlock through the spinlock.
            if (list_front(&mutex->BlockQueue) == NULL) {
                __ClearFlags(mutex, MUTEX_FLAG_PENDING);
            }
            break;
        }

        // block task and then reenable interrupts
        oserr = SchedulerBlock(&mutex->BlockQueue, deadline);
        if (oserr == OS_EOK) {
            SpinlockRelease(&mutex->Lock);
            InterruptRestoreState(intStatus);
            ArchThreadYield();
            oserr = SchedulerGetTimeoutReason();
        }

        // at this point we've been waken up either by an unlock or timeout
        if (oserr == OS_ETIMEOUT) {
            return OS_ETIMEOUT;
        }

        // was the mutex destroyed
        if (__HasFlags(mutex, MUTEX_FLAG_INVALID)) {
            return OS_EINVALPARAMS;
        }

        // try acquiring the mutex
        intStatus = InterruptDisable();
        SpinlockAcquire(&mutex->Lock);
        if (__TryQuickLock(mutex, &owner) == OS_EOK) {
            break;
        }
    }

exit:
    SpinlockRelease(&mutex->Lock);
    InterruptRestoreState(intStatus);
    return OS_EOK;
}

void
MutexConstruct(
    _In_ Mutex_t*     mutex,
    _In_ unsigned int configuration)
{
    assert(mutex != NULL);

    list_construct(&mutex->BlockQueue);
    SpinlockConstruct(&mutex->Lock);
    mutex->Owner          = UUID_INVALID;
    mutex->Flags          = configuration;
    mutex->ReferenceCount = 0;
}

void
MutexDestruct(
    _In_ Mutex_t* mutex)
{
    element_t* waiter;
    irqstate_t intStatus;

    assert(mutex != NULL);

    // first mark the mutex invalid
    mutex->ReferenceCount = 0;
    __SetFlags(mutex, MUTEX_FLAG_INVALID);
    __ClearFlags(mutex, MUTEX_FLAG_PENDING);
    atomic_store(&mutex->Owner, UUID_INVALID);

    // Interrupts are off for the same reason as in MutexUnlock.
    intStatus = InterruptDisable();
    SpinlockAcquire(&mutex->Lock);
    waiter = list_front(&mutex->BlockQueue);
    while (waiter) {
        list_remove(&mutex->BlockQueue, waiter);
        (void)SchedulerQueueObject(waiter->value);
        waiter = list_front(&mutex->BlockQueue);
    }
    SpinlockRelease(&mutex->Lock);
    InterruptRestoreState(intStatus);
}

oserr_t
MutexTryLock(
    _In_ Mutex_t* mutex)
{
    uuid_t owner;

    if (!mutex) {
        return OS_EINVALPARAMS;
    }
    return __TryQuickLock(mutex, &owner);
}

void
MutexLock(
    _In_ Mutex_t* mutex)
{
    if (!mutex) {
        return;
    }
    (void)__SlowLock(mutex, 0);
}

oserr_t
MutexLockTimed(
    _In_ Mutex_t*       mutex,
    _In_ OSTimestamp_t* deadline)
{
    if (!mutex || !__HasFlags(mutex, MUTEX_FLAG_TIMED)) {
        return OS_EINVALPARAMS;
    }
    return __SlowLock(mutex, deadline);
}

void
MutexUnlock(
    _In_ Mutex_t* mutex)
{
    element_t* waiter;
    uuid_t     owner;
    irqstate_t intStatus;

    if (!mutex) {
        return;
    }

    // protect against bad free
    owner = atomic_load(&mutex->Owner);
    if (owner != ThreadCurrentHandle()) {
        return;
    }

    // protect against recursion
    mutex->ReferenceCount--;
    if (mutex->ReferenceCount) {
        return;
    }

    // free the lock immediately
    atomic_store(&mutex->Owner, UUID_INVALID);
    if (!__HasFlags(mutex, MUTEX_FLAG_PENDING))
        return;

    // Keep interrupts off while we hold the spinlock. A waiter in __SlowLock
    // spins on it with interrupts off. If we were preempted here, a waiter on
    // the same core would never let us run again to release it.
    intStatus = InterruptDisable();
    SpinlockAcquire(&mutex->Lock);
    waiter = list_front(&mutex->BlockQueue);
    if (waiter) {
        list_remove(&mutex->BlockQueue, waiter);
        SchedulerQueueObject(waiter->value);

        if (!list_front(&mutex->BlockQueue)) {
            __ClearFlags(mutex, MUTEX_FLAG_PENDING);
        }
    }
    SpinlockRelease(&mutex->Lock);
    InterruptRestoreState(intStatus);
}
