/**
 * MollenOS
 *
 * Copyright 2016, Philip Meulengracht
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
 * * Read that scheduler could move to userspace? Interesting thought-experiment *
 * Multilevel Feedback Scheduler
 *  - Implements scheduling of threads by having a specified number of queues
 *    where each queue has a different timeslice, the longer a thread is running
 *    the less priority it gets, however longer timeslices it gets.
 */

#define __MODULE "scheduler"
//#define __TRACE

#define __need_minmax
#include <assert.h>
#include <arch/cpu.h>
#include <arch/thread.h>
#include <component/cpu.h>
#include <component/domain.h>
#include <component/timer.h>
#include <debug.h>
#include <ds/list.h>
#include <os/types/deviceio.h>
#include <os/volatile.h>
#include <heap.h>
#include <machine.h>
#include <scheduler.h>
#include <string.h>

#define EVENT_EXECUTE      0
#define EVENT_QUEUE        1
#define EVENT_QUEUE_FINISH 2
#define EVENT_BLOCK        3
#define EVENT_SCHEDULE     4

#define STATE_INVALID  0
#define STATE_INITIAL  1
#define STATE_QUEUEING 2 // Transition State
#define STATE_QUEUED   3
#define STATE_BLOCKING 4 // Transition State
#define STATE_BLOCKED  5
#define STATE_RUNNING  6

// The state of a thread in the scheduler, and its place in the queues of its core.
// WakeMessage carries a wake to that core when another core sends it. One message
// is enough: the sender moves the object to STATE_QUEUEING first, and no other
// wake is accepted until __QueueForScheduler on its core has ended that state.
// With its own message a wake never fails for lack of one, however many threads
// are woken at once.
//
// all timing units are in nanoseconds
typedef struct SchedulerObject {
    element_t               Header;
    _Atomic(int)            State;
    unsigned int            Flags;
    uuid_t                  CoreId;
    clock_t                 TimeSlice;
    clock_t                 TimeSliceLeft;
    int                     Queue;
    struct SchedulerObject* Link;
    void*                   Object;
    
    list_t*                 WaitQueueHandle;
    OSTimestamp_t           WakeUpTime;
    oserr_t                 TimeoutReason;

    TxuMessage_t            WakeMessage;
} SchedulerObject_t;

static struct Transition {
    int SourceState;
    int Event;
    int TargetState;
} g_stateTransitions[] = {
    { STATE_INITIAL,  EVENT_QUEUE,        STATE_QUEUEING },
    { STATE_QUEUEING, EVENT_QUEUE_FINISH, STATE_QUEUED   },
    { STATE_QUEUED,   EVENT_EXECUTE,      STATE_RUNNING  },
    { STATE_RUNNING,  EVENT_SCHEDULE,     STATE_QUEUEING },
    { STATE_RUNNING,  EVENT_BLOCK,        STATE_BLOCKING },
    { STATE_BLOCKING, EVENT_QUEUE,        STATE_RUNNING  },
    { STATE_BLOCKING, EVENT_SCHEDULE,     STATE_BLOCKED  },
    { STATE_BLOCKED,  EVENT_QUEUE,        STATE_QUEUEING }
};

#ifdef __TRACE
static char* EventDescriptions[] = {
    "EVENT_EXECUTE",
    "EVENT_QUEUE",
    "EVENT_QUEUE_FINISH",
    "EVENT_BLOCK",
    "EVENT_SCHEDULE"
};

static char* StateDescriptions[] = {
    "STATE_INVALID",
    "STATE_INITIAL",
    "STATE_QUEUEING",
    "STATE_QUEUED",
    "STATE_BLOCKING",
    "STATE_BLOCKED",
    "STATE_RUNNING"
};
#endif

static int
GetAvailableTransition(
    _In_ int State,
    _In_ int Event)
{
    for (int i = 0; i < SIZEOF_ARRAY(g_stateTransitions); i++) {
        struct Transition* transition = &g_stateTransitions[i];
        if (transition->SourceState == State && transition->Event == Event) {
            return transition->TargetState;
        }
    }
    return STATE_INVALID;
}

static int
ExecuteEvent(
    _In_ SchedulerObject_t* schedulerObject,
    _In_ int                event)
{
    int state = atomic_load(&schedulerObject->State);
    int resultState;
    int update;
    
TryAgain:
    resultState = GetAvailableTransition(state, event);
    if (resultState != STATE_INVALID) {
        update = atomic_compare_exchange_strong(&schedulerObject->State, &state, resultState);
        if (!update) {
            goto TryAgain;
        }
    } else {
        TRACE("ExecuteEvent unhandled %s in %s",
              EventDescriptions[event], StateDescriptions[state]);
    }

    TRACE("ExecuteEvent %s, %s => %s",
          EventDescriptions[event], StateDescriptions[state], StateDescriptions[resultState]);
    return resultState;
}

static Scheduler_t*
SchedulerGetFromCore(
        _In_ uuid_t coreId)
{
    return CpuCoreScheduler(GetProcessorCore(coreId));
}

static SchedulerObject_t*
SchedulerGetCurrentObject(
        _In_ uuid_t coreId)
{
    Thread_t* thread = CpuCoreCurrentThread(GetProcessorCore(coreId));
    if (!thread) {
        return NULL;
    }
    return ThreadSchedulerHandle(thread);
}

static const char*
GetNameOfObject(
    _In_ SchedulerObject_t* object)
{
    Thread_t* Thread = object->Object;
    return ThreadName(Thread);
}

static void
__AppendToQueue(
    _In_ SchedulerQueue_t*  queue,
    _In_ SchedulerObject_t* start,
    _In_ SchedulerObject_t* end)
{
    // Always make sure end is pointing to nothing
    end->Link = NULL;
    
    // Get the tail pointer of the queue to append
    if (queue->Head == NULL) {
        queue->Head = start;
        queue->Tail = end;
    } else {
        queue->Tail->Link = start;
        queue->Tail       = end;
    }
}

static oserr_t
__RemoveFromQueue(
    _In_ SchedulerQueue_t*  queue,
    _In_ SchedulerObject_t* object)
{
    SchedulerObject_t* current  = queue->Head;
    SchedulerObject_t* previous = NULL;

    while (current) {
        if (current == object) {
            // Two cases, previous is NULL, or not
            if (previous == NULL) queue->Head    = current->Link;
            else previous->Link = current->Link;

            // Were we also the tail pointer?
            if (queue->Tail == current) {
                if (previous == NULL) queue->Tail = current->Link;
                else queue->Tail = previous;
            }
            
            // Reset link
            object->Link = NULL;
            return OS_EOK;
        }
        previous = current;
        current  = current->Link;
    }
    return OS_ENOENT;
}

static void
__QueueForScheduler(
        _In_ Scheduler_t*       scheduler,
        _In_ SchedulerObject_t* object,
        _In_ int                outsideAdvance)
{
    int resultState;
    
    // Verify it doesn't exist in sleep queue, and check both the case where
    // it is the end of the list and if it's not
    if (object->Link != NULL ||
        scheduler->SleepQueue.Tail == object ||
        scheduler->SleepQueue.Head == object) {
        __RemoveFromQueue(&scheduler->SleepQueue, object);
    }

    resultState = ExecuteEvent(object, EVENT_QUEUE_FINISH);
    if (resultState == STATE_INVALID) {
        FATAL(FATAL_SCOPE_KERNEL, "__QueueForScheduler object was NOT in correct state for queueing");
    }
    __AppendToQueue(&scheduler->Queues[object->Queue], object, object);
}

static void
__QueueOnCoreFunction(
    _In_ void* context)
{
    Scheduler_t*       scheduler = CpuCoreScheduler(CpuCoreCurrent());
    SchedulerObject_t* object    = (SchedulerObject_t*)context;
    __QueueForScheduler(scheduler, object, 1);

    if (ThreadIsCurrentIdle(object->CoreId)) {
        ArchThreadYield();
    }
}

static inline oserr_t
__QueueObjectImmediately(
    _In_ SchedulerObject_t* object)
{
    SystemCpuCore_t* core      = CpuCoreCurrent();
    Scheduler_t*     scheduler = CpuCoreScheduler(core);
    
    // If the object is running on our core, just append it
    if (CpuCoreId(core) == object->CoreId) {
        SpinlockAcquireIrq(&scheduler->SyncObject);
        __QueueForScheduler(scheduler, object, 1);
        SpinlockReleaseIrq(&scheduler->SyncObject);

        // If we are running on the idle thread, we can switch immediately, unless
        if (scheduler->Enabled && ThreadIsCurrentIdle(CpuCoreId(core))) {
            ArchThreadYield();
        }
        return OS_EOK;
    } else {
        return TxuMessageSendStored(object->CoreId, &object->WakeMessage, __QueueOnCoreFunction, object);
    }
}

static void
__AllocateScheduler(
    _In_ SchedulerObject_t* object)
{
    SystemDomain_t*  domain    = GetCurrentDomain();
    SystemCpu_t*     coreGroup = &GetMachine()->Processor;
    SystemCpuCore_t* iter;
    Scheduler_t*     scheduler;
    uuid_t           coreId;
    
    // Select the default core range
    if (domain != NULL) {
        // Use the core range from our domain
        coreGroup = &domain->CoreGroup;
    }
    scheduler = CpuCoreScheduler(coreGroup->Cores);
    coreId    = CpuCoreId(coreGroup->Cores);
    iter      = CpuCoreNext(coreGroup->Cores);
    
    // Allocate a processor core for this object
    while (iter) {
        Scheduler_t*  iterScheduler = CpuCoreScheduler(iter);
        unsigned long bandwidth1;
        unsigned long bandwidth2;
        
        // Skip cores not booted yet, their scheduler is not initialized
        smp_rmb();
        if (!(CpuCoreState(iter) & CpuStateRunning)) {
            iter = CpuCoreNext(iter);
            continue;
        }

        bandwidth1 = atomic_load(&iterScheduler->Bandwidth);
        bandwidth2 = atomic_load(&scheduler->Bandwidth);
        if (bandwidth1 < bandwidth2) {
            scheduler = iterScheduler;
            coreId    = CpuCoreId(iter);
        }

        iter = CpuCoreNext(iter);
    }
    
    // Select whatever we end up with
    object->CoreId = coreId;
    
    // Add pressure on this scheduler
    atomic_fetch_add(&scheduler->Bandwidth, object->TimeSlice);
    atomic_fetch_add(&scheduler->ObjectCount, 1);
}

SchedulerObject_t*
SchedulerCreateObject(
    _In_ void*        payload,
    _In_ unsigned int flags)
{
    SchedulerObject_t* object = kmalloc(sizeof(SchedulerObject_t));
    if (!object) {
        return NULL;
    }
    
    memset(object, 0, sizeof(SchedulerObject_t));
    ELEMENT_INIT(&object->Header, 0, object);
    object->State  = STATE_INITIAL;
    object->Object = payload;

    if (flags & THREADING_IDLE) {
        object->Queue     = SCHEDULER_LEVEL_LOW;
        object->TimeSlice = SCHEDULER_TIMESLICE_INITIAL + (SCHEDULER_LEVEL_LOW * SCHEDULER_TIMESLICE_STEP);
        object->CoreId    = ArchProcessorCoreId();
        WRITE_VOLATILE(object->Flags, SCHEDULER_FLAG_BOUND);
        // This only happens on the running core, no need for barriers.
    } else {
        object->Queue     = 0;
        object->TimeSlice = SCHEDULER_TIMESLICE_INITIAL;
        __AllocateScheduler(object);
        smp_mb();
    }

    object->TimeSliceLeft = object->TimeSlice;
    return object;
}

void
SchedulerDestroyObject(
    _In_ SchedulerObject_t* object)
{
    Scheduler_t* scheduler = SchedulerGetFromCore(object->CoreId);
    
    // Remove pressure, and explicit put a memory barrier to push the
    // memory writes to other cores that allocate objects
    atomic_fetch_sub(&scheduler->Bandwidth, object->TimeSlice);
    atomic_fetch_sub(&scheduler->ObjectCount, 1);
    
    kfree(object);
}

// A finite deadline further ahead of the monotonic clock than this (about
// 8.5 years) is reported. A wall clock time (seconds since 2000, about
// 8.5e8 in 2026) passed as a deadline by mistake is that far ahead.
#define SCHEDULER_FAR_DEADLINE_SECONDS (1LL << 28)

// Whether the far deadline report has been printed. It is printed once per
// boot, as the screen of some machines is the only log output.
enum __FarDeadlineReport {
    __FAR_DEADLINE_NOT_REPORTED,
    __FAR_DEADLINE_REPORTED
};
static _Atomic(int) g_farDeadlineReport = __FAR_DEADLINE_NOT_REPORTED;

// Reports, once per boot, a finite deadline that is so far ahead that the
// caller most likely passed a wall clock time. The deadline is used as given.
static void
__ReportFarDeadline(
        _In_ SchedulerObject_t*   object,
        _In_ const OSTimestamp_t* deadline)
{
    OSTimestamp_t now;
    int           expected = __FAR_DEADLINE_NOT_REPORTED;

    // The monotonic clock is never negative, so a deadline below the limit
    // cannot be that far ahead, and the clock is read only for the rest.
    // Seconds == INT64_MAX means "no end" on purpose: it is OS_DEADLINE_INFINITE,
    // and the value that the C11 timed waits (librt/libc/threads/timed.c)
    // saturate a far TIME_UTC deadline to.
    if (deadline->Seconds <= SCHEDULER_FAR_DEADLINE_SECONDS || deadline->Seconds == INT64_MAX) {
        return;
    }

    SystemTimerGetMonotonicTime(&now);
    if (deadline->Seconds - now.Seconds <= SCHEDULER_FAR_DEADLINE_SECONDS) {
        return;
    }

    if (!atomic_compare_exchange_strong(&g_farDeadlineReport, &expected, __FAR_DEADLINE_REPORTED)) {
        return;
    }
    WARNING("Scheduler: thread %s waits for a deadline %lli s ahead (at %lli s on the monotonic clock), "
            "was a wall clock time passed? Reported once per boot.",
            GetNameOfObject(object), (long long)(deadline->Seconds - now.Seconds),
            (long long)deadline->Seconds);
}

// Stores the deadline of a wait. Deadlines are absolute times on the
// monotonic clock (SystemTimerGetMonotonicTime). NULL means no deadline,
// which is stored as zero.
static inline void
__SetDeadline(
        _In_ SchedulerObject_t* object,
        _In_ OSTimestamp_t*     deadline)
{
    if (deadline == NULL) {
        object->WakeUpTime.Seconds = 0;
        object->WakeUpTime.Nanoseconds = 0;
        return;
    }

    object->WakeUpTime.Seconds = deadline->Seconds;
    object->WakeUpTime.Nanoseconds = deadline->Nanoseconds;
    __ReportFarDeadline(object, &object->WakeUpTime);
}

oserr_t
SchedulerSleep(
        _In_ OSTimestamp_t* deadline)
{
    SchedulerObject_t* object;

    if (deadline == NULL) {
        ERROR("SchedulerSleep deadline must be provided");
        return OS_EINVALPARAMS;
    }

    object = SchedulerGetCurrentObject(ArchProcessorCoreId());
    if (object == NULL) { // This can be called before scheduler is available
        SystemTimerStall(deadline);
        return OS_EOK;
    }

    __SetDeadline(object, deadline);
    object->TimeoutReason   = OS_EOK;
    object->WaitQueueHandle = NULL;
    
    // We don't check return state here as we can only ever be in running
    // state at this point
    (void)ExecuteEvent(object, EVENT_BLOCK);
    
    // The moment we change this while the TimeLeft is set, the
    // sleep will automatically get started
    ArchThreadYield();

    smp_rmb();
    if (object->TimeoutReason != OS_ETIMEOUT) {
        return OS_EINTERRUPTED;
    }
    return OS_EOK;
}

oserr_t
SchedulerBlock(
    _In_ list_t*        blockQueue,
    _In_ OSTimestamp_t* deadline)
{
    SchedulerObject_t* object;

    object = SchedulerGetCurrentObject(ArchProcessorCoreId());
    assert(object != NULL);

    TRACE("SchedulerBlock(ns=%" PRIuIN ")", ns);

    __SetDeadline(object, deadline);
    object->TimeoutReason   = OS_EOK;
    object->WaitQueueHandle = blockQueue;

    // We don't check return state here as we can only ever be in running
    // state at this point
    (void)ExecuteEvent(object, EVENT_BLOCK);
    
    // Without a queue the caller tracks the waiting thread itself. For now the
    // lists include a lock, which perform memory barriers
    if (blockQueue != NULL) {
        list_append(blockQueue, &object->Header);
    }
    return OS_EOK;
}

// Breaks the block of an object that belongs to another core. Returns STATE_QUEUEING
// if this call broke it, or STATE_INVALID if there was no block to break.
//
// A block that is still under way (STATE_BLOCKING) must not be cancelled from here.
// Its thread would run on at once, while the caller has yet to take it off the wait
// queue and store the reason. Both could then hit the next wait of the thread. So
// wait until its core has switched it out. A STATE_BLOCKED thread cannot run before
// the caller sends it to its core.
//
// The wait is short. The thread is on its way from SchedulerBlock to its yield, and
// an interrupt that switches threads on its core completes the block too. It cannot
// deadlock, because the thread needs nothing from the caller to get there.
// __TerminateWithChildren, the caller on another core, holds at most the mutexes of
// threads (SyncObject) and has interrupts enabled.
static int
__BreakBlockOnOtherCore(
    _In_ SchedulerObject_t* object)
{
    int state;

    do {
        state = atomic_load(&object->State);
        while (state == STATE_BLOCKING) {
            state = atomic_load(&object->State);
        }

        // The thread is new, ready or running, so there is no block to break.
        if (state != STATE_BLOCKED) {
            return STATE_INVALID;
        }

        // When this fails, another core or the timeout was faster. The thread can
        // even be on its way into its next block, so look at the state again.
    } while (!atomic_compare_exchange_strong(&object->State, &state, STATE_QUEUEING));
    return STATE_QUEUEING;
}

void
SchedulerExpediteObject(
    _In_ SchedulerObject_t* object)
{
    int resultState;
    TRACE("SchedulerExpediteObject()");

    // On its own core the thread does not run during this call, so a block that is
    // still under way can be cancelled directly. CoreId never changes.
    if (object->CoreId == ArchProcessorCoreId()) {
        resultState = ExecuteEvent(object, EVENT_QUEUE);
    } else {
        resultState = __BreakBlockOnOtherCore(object);
    }

    if (resultState != STATE_INVALID) {
        if (object->WaitQueueHandle != NULL) {
            (void)list_remove(object->WaitQueueHandle, &object->Header);
        }
        object->TimeoutReason = OS_EINTERRUPTED;
        
        // Either the resulting state is RUNNING which means we cancelled the block,
        // the rest is then up to the scheduler, or we update the state to QUEUEING,
        // which means we must initiate a queue operation.
        if (resultState == STATE_QUEUEING) {
            __QueueObjectImmediately(object);
        }
    }
    else {
        TRACE("SchedulerExpediteObject object 0x%" PRIxIN " was in invalid state", object);
    }
}

enum SchedulerReadyResult
SchedulerMakeReady(
    _In_ SchedulerObject_t* object)
{
    int resultState;

    TRACE("SchedulerMakeReady()");

    assert(object != NULL);

    resultState = ExecuteEvent(object, EVENT_QUEUE);
    if (resultState == STATE_INVALID) {
        return SchedulerReadyResult_NOT_BLOCKED;
    }

    // Either the resulting state is RUNNING which means we cancelled the block,
    // the rest is then up to the scheduler, or we update the state to QUEUEING,
    // which means a queue operation must follow.
    if (resultState == STATE_QUEUEING) {
        return SchedulerReadyResult_SEND_NEEDED;
    }
    return SchedulerReadyResult_BLOCK_CANCELLED;
}

oserr_t
SchedulerSendReadyObject(
    _In_ SchedulerObject_t* object)
{
    TRACE("SchedulerSendReadyObject()");

    assert(object != NULL);

    return __QueueObjectImmediately(object);
}

oserr_t
SchedulerQueueObject(
    _In_ SchedulerObject_t* object)
{
    enum SchedulerReadyResult result;

    TRACE("SchedulerQueueObject()");

    assert(object != NULL);

    result = SchedulerMakeReady(object);
    if (result == SchedulerReadyResult_NOT_BLOCKED) {
        WARNING("SchedulerQueueObject object %s was in invalid state", GetNameOfObject(object));
        return OS_EINVALPARAMS;
    }

    if (result == SchedulerReadyResult_SEND_NEEDED) {
        return SchedulerSendReadyObject(object);
    }
    return OS_EOK;
}

int
SchedulerObjectGetQueue(
    _In_ SchedulerObject_t* object)
{
    assert(object != NULL);
    
    smp_rmb();
    return object->Queue;
}

uuid_t
SchedulerObjectGetAffinity(
    _In_ SchedulerObject_t* object)
{
    assert(object != NULL);
    return object->CoreId;
}

oserr_t
SchedulerGetTimeoutReason(void)
{
    SchedulerObject_t* object = SchedulerGetCurrentObject(ArchProcessorCoreId());
    assert(object != NULL);
    
    return object->TimeoutReason;
}

void SchedulerDisable(void)
{
    Scheduler_t* scheduler = SchedulerGetFromCore(ArchProcessorCoreId());

    scheduler->Enabled = 0;
}

void SchedulerEnable(void)
{
    uuid_t       coreId    = ArchProcessorCoreId();
    Scheduler_t* scheduler = SchedulerGetFromCore(coreId);
    if (scheduler->Enabled) {
        return;
    }

    scheduler->Enabled = 1;
    if (ThreadIsCurrentIdle(coreId)) {
        ArchThreadYield();
    }
}

static void
__UpdatePressureForObject(
        _In_ Scheduler_t*       scheduler,
        _In_ SchedulerObject_t* object,
        _In_ int                newPressureRank)
{
    if (newPressureRank != object->Queue) {
        atomic_fetch_sub(&scheduler->Bandwidth, object->TimeSlice);

        object->Queue         = newPressureRank;
        object->TimeSlice     = (newPressureRank * SCHEDULER_TIMESLICE_STEP) + SCHEDULER_TIMESLICE_INITIAL;
        object->TimeSliceLeft = object->TimeSlice;
        atomic_fetch_add(&scheduler->Bandwidth, object->TimeSlice);
    }
}

static void
__Boost(
        _In_ Scheduler_t* scheduler)
{
    for (int i = 1; i < SCHEDULER_LEVEL_CRITICAL; i++) {
        if (scheduler->Queues[i].Head) {
            __AppendToQueue(&scheduler->Queues[0],
                            scheduler->Queues[i].Head,
                            scheduler->Queues[i].Tail);
            scheduler->Queues[i].Head = NULL;
            scheduler->Queues[i].Tail = NULL;
        }
    }
}

static void
__PerformObjectTimeout(
        _In_ Scheduler_t*       scheduler,
        _In_ SchedulerObject_t* object)
{
    int state = STATE_BLOCKED;

    // A remote wakeup could change the object before its queue callback runs here.
    if (!atomic_compare_exchange_strong(&object->State, &state, STATE_QUEUEING)) {
        if (state == STATE_QUEUEING) {
            // Stop tracking this timeout, but leave the runnable queue and wait
            // result to the pending wakeup. Queue links belong to this core.
            __RemoveFromQueue(&scheduler->SleepQueue, object);
        } else {
            WARNING("__PerformObjectTimeout object 0x%" PRIxIN " was in invalid state %i", object, state);
        }
        return;
    }

    object->WakeUpTime.Seconds = 0;
    object->WakeUpTime.Nanoseconds = 0;
    if (object->WaitQueueHandle != NULL) {
        (void)list_remove(object->WaitQueueHandle, &object->Header);
    }

    object->TimeoutReason = OS_ETIMEOUT;
    __QueueForScheduler(scheduler, object, 0);
}

static inline bool
__HasDeadlineSet(
        _In_ SchedulerObject_t* schedulerObject)
{
    if (schedulerObject->WakeUpTime.Seconds != 0 ||
        schedulerObject->WakeUpTime.Nanoseconds != 0) {
        return true;
    }
    return false;
}

static clock_t
__SleepTimeRemaining(
    _In_ const OSTimestamp_t* deadline,
    _In_ const OSTimestamp_t* currentTime)
{
    clock_t  maximum = (clock_t)__MASK - 1;
    uint64_t seconds;
    int64_t  nanoseconds;

    // Both timestamps are normalized and deadline is later than currentTime.
    // Unsigned subtraction also covers dates on opposite sides of the epoch.
    seconds = (uint64_t)deadline->Seconds - (uint64_t)currentTime->Seconds;
    nanoseconds = deadline->Nanoseconds - currentTime->Nanoseconds;
    if (nanoseconds < 0) {
        seconds--;
        nanoseconds += NSEC_PER_SEC;
    }

    // Keep finite waits distinct from __MASK, which disables an idle timer.
    // The absolute deadline stays on the sleeper for the next timer update.
    if (seconds > (maximum - (uint64_t)nanoseconds) / NSEC_PER_SEC) {
        return maximum;
    }
    return seconds * NSEC_PER_SEC + (uint64_t)nanoseconds;
}

// The sleep list is thread-safe due to the fact that the function that removes
// from the sleep queue is only called on this core, while the function that adds
// is also only called on this core, and the list here is only iterated on this core.
static clock_t
__UpdateSleepQueue(
        _In_ Scheduler_t*       scheduler,
        _In_ OSTimestamp_t*     currentTime)
{
    clock_t            nextUpdate = __MASK;
    SchedulerObject_t* i          = scheduler->SleepQueue.Head;
    SchedulerObject_t* next;
    clock_t            remaining;

    while (i) {
        // store the link as __PerformObjectTimeout may modify it
        next = i->Link;
        
        // Check if the thread has a deadline set
        if (__HasDeadlineSet(i)) {
            if (OSTimestampCompare(currentTime, &i->WakeUpTime) >= 0) {
                __PerformObjectTimeout(scheduler, i);
            } else {
                remaining = __SleepTimeRemaining(&i->WakeUpTime, currentTime);
                nextUpdate = MIN(nextUpdate, remaining);
            }
        }
        i = next;
    }
    return nextUpdate;
}

static void
__HandleObjectRequeue(
        _In_ Scheduler_t*       scheduler,
        _In_ SchedulerObject_t* object,
        _In_ int                preemptive)
{
    int resultState;

    resultState = ExecuteEvent(object, EVENT_SCHEDULE);
    if (resultState == STATE_INVALID) {
        FATAL(FATAL_SCOPE_KERNEL, "__HandleObjectRequeue encounted a state that was not running/blocking");
    }
    
    // Accepted outcome states currently are QUEUEING & BLOCKED
    if (resultState == STATE_QUEUEING) {
        TRACE("__HandleObjectRequeue reschedule");
        // Did it yield itself?
        if (preemptive) {
            // Nah, we interrupted it, demote it for that unless we are at max
            // priority queue.
            if (object->Queue < SCHEDULER_LEVEL_LOW) {
                __UpdatePressureForObject(scheduler, object, object->Queue + 1);
            }
        }
        __QueueForScheduler(scheduler, object, 0);
    } else if (__HasDeadlineSet(object)) {
        TRACE("__HandleObjectRequeue sleep 0x%llx (Head 0x%llx, Tail 0x%llx)",
              object->Link, scheduler->SleepQueue.Head, scheduler->SleepQueue.Tail);
        // OK, so we are blocking this object which means we won't be
        // queuing the object up again, should we track the sleep?
        __AppendToQueue(&scheduler->SleepQueue, object, object);
    }
}

void*
SchedulerAdvance(
    _In_  SchedulerObject_t* object,
    _In_  int                preemptive,
    _In_  clock_t            nanosecondsPassed,
    _Out_ clock_t*           nextDeadlineOut)
{
    Scheduler_t*       scheduler  = CpuCoreScheduler(CpuCoreCurrent());
    SchedulerObject_t* nextObject = NULL;
    clock_t            nextDeadline;
    OSTimestamp_t      currentTime;
    int                i;
    TRACE("SchedulerAdvance(current 0x%llx, forced %i, ns-passed %llu)",
          object, preemptive, nanosecondsPassed);

    // Allow Object to be NULL but not NextDeadlineOut
    assert(nextDeadlineOut != NULL);

    // Get current timestamp, we need it to look at sleep queue and
    // calculate time until next boost. Deadlines are monotonic times, so a
    // change of the wall clock never moves them.
    SystemTimerGetMonotonicTime(&currentTime);

    // In one case we can skip the whole requeue etc. etc. This happens when there
    // was a sleep event before the objects time-slice is out. Adjust and continue
    if (object != NULL &&
        preemptive &&
        nanosecondsPassed < object->TimeSliceLeft &&
        atomic_load(&object->State) == STATE_RUNNING) {
        
        // Steps to take here is, adjusting the current time-slice,
        // updating the sleep queue and returning the current task again
        object->TimeSliceLeft -= nanosecondsPassed;
        nextDeadline = __UpdateSleepQueue(scheduler, &currentTime);
        
        *nextDeadlineOut = MIN(object->TimeSliceLeft, nextDeadline);
        TRACE("SchedulerAdvance redeploy next deadline %llu", *nextDeadlineOut);
        return object->Object;
    }

    // Handle the scheduled object first. The only times it's up to this function
    // to requeue immediately is if the thread was running. Otherwise, it's because
    // we've been interrupted or blocked.
    if (object != NULL) {
        __HandleObjectRequeue(scheduler, object, preemptive);
    }
    
    // Include the object just put to sleep, even if it was the last runnable
    // thread. The scheduler policy is we must always return a next deadline if
    // possible.
    nextDeadline = __UpdateSleepQueue(scheduler, &currentTime);

    // Get next object
    for (i = 0; i < SCHEDULER_LEVEL_COUNT; i++) {
        if (scheduler->Queues[i].Head != NULL) {
            nextObject = scheduler->Queues[i].Head;
            __RemoveFromQueue(&scheduler->Queues[i], nextObject);
            __UpdatePressureForObject(scheduler, nextObject, i);
            nextDeadline = MIN(nextObject->TimeSlice, nextDeadline);
            ExecuteEvent(nextObject, EVENT_EXECUTE);
            break;
        }
    }
    
    // Handle the boost timer as long as there are active objects running
    // if we run out of objects then boosting makes no sense
    if (nextObject != NULL) {
        // Handle the boost timer
        if (OSTimestampIsZero(&scheduler->LastBoost)) {
            OSTimestampCopy(&scheduler->LastBoost, &currentTime);
        } else {
            OSTimestamp_t boostDiff;
            clock_t       timeDiff;
            OSTimestampSubtract(&boostDiff, &currentTime, &scheduler->LastBoost);

            timeDiff = (boostDiff.Seconds * MSEC_PER_SEC) + (boostDiff.Nanoseconds / NSEC_PER_MSEC);
            if (timeDiff >= SCHEDULER_BOOST_MS) {
                __Boost(scheduler);
                OSTimestampCopy(&scheduler->LastBoost, &currentTime);
            }
        }
        *nextDeadlineOut = nextDeadline;
        TRACE("SchedulerAdvance next 0x%llx, deadline in %llu", nextObject, nextDeadline);
    } else {
        // Reset boost
        scheduler->LastBoost.Seconds = 0;
        scheduler->LastBoost.Nanoseconds = 0;
        *nextDeadlineOut = (nextDeadline == __MASK) ? 0 : nextDeadline;
        TRACE("SchedulerAdvance no next object, deadline in %llu", *nextDeadlineOut);
    }
    
    return (nextObject == NULL) ? NULL : nextObject->Object;
}
