/**
 * Copyright 2015, Philip Meulengracht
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
 * Threading Interface
 * - Handles all common threading across architectures
 *   and implements systems like signaling, synchronization and rpc
 */

#ifndef __VALI_THREADING_PRIVATE_H__
#define __VALI_THREADING_PRIVATE_H__

#include <os/osdefs.h>
#include <os/types/async.h>
#include <arch/platform.h>
#include <component/cpu.h>

// Forward some structures we need
DECL_STRUCT(MemorySpace);
DECL_STRUCT(SystemProcess);
DECL_STRUCT(SchedulerObject);
DECL_STRUCT(streambuffer);

#ifndef __THREADING_ENTRY
#define __THREADING_ENTRY
typedef void(*ThreadEntry_t)(void*);
#endif

typedef struct ThreadSignal {
    int          Signal;
    void*        Argument;
    unsigned int Flags;
} ThreadSignal_t;

/**
 * @brief Tells whether the signal message of a thread is on its way to a core.
 * Stored in ThreadSignals_t::MessageState. A new thread is zeroed memory, so
 * IDLE must be zero.
 */
enum ThreadSignalMessageState {
    // The message is in no queue. The next sender on another core can send it.
    ThreadSignalMessage_IDLE = 0,

    // The message has been sent, and its callback has not started to look at
    // the signals yet. It must not be sent again, as it is in a core's queue.
    ThreadSignalMessage_SENT
};

/**
 * @brief The signals of a thread and the message that announces them.
 * Pending counts the entries in Signals. Bit n of Mask blocks signal n.
 *
 * A signal from another core needs a message to the core of the thread. The
 * thread has its own, so a signal never fails for lack of a free one. One is
 * enough, because its callback handles every signal in the queue.
 */
typedef struct ThreadSignals {
    streambuffer_t* Signals;
    _Atomic(int)    Pending;
    unsigned int    Mask;

    // Only the sender that changes MessageState from IDLE to SENT may send
    // Message. Only the callback of Message sets the state back to IDLE.
    _Atomic(int)    MessageState;
    TxuMessage_t    Message;
} ThreadSignals_t;

/**
 * @brief Execution state stored in Thread_t::State. Creation starts at
 * INITIALIZING, then __MarkThreadReady sets RUNNING. A termination request can
 * replace either state with TERMINATING. The thread itself sets STOPPED at the
 * end of ThreadExit. ThreadingFinish sets FINISHED once the stack is unused. A
 * thread that is ended in user code or before its first run skips STOPPED. The
 * global handle's references separately control cleanup.
 * Compare named states explicitly. Their numeric values are not in time order,
 * and RUNNING is zero, so a boolean test cannot distinguish completion.
 */
enum ThreadState {
    // Normal execution, including time spent queued or blocked in a wait.
    ThreadState_RUNNING = 0,

    // Exit has been requested, and the thread may still be running. Kernel code
    // it is in the middle of runs to its end, across any number of switches.
    // ThreadingAdvance only ends the thread in user code or before its first run.
    ThreadState_TERMINATING,

    // The thread has reached the end of ThreadExit and holds nothing of the
    // kernel. The next switch ends it. Its stack may still be in use until then.
    // Only ThreadExit sets this state, and only for the calling thread.
    ThreadState_STOPPED,

    // The thread cannot run again. Joiners can read RetCode. References may
    // still keep the record allocated after this state is reached.
    ThreadState_FINISHED,

    // The thread has a global handle but is not fully built, so lookups by
    // handle must treat it as missing. A parent can still flag it as
    // TERMINATING, and its creator must keep that when it queues the thread.
    ThreadState_INITIALIZING
};

typedef struct Thread {
    MemorySpace_t*          MemorySpace;
    uuid_t                  MemorySpaceHandle;
    SchedulerObject_t*      SchedulerObject;
    Context_t*              ContextActive;

    uuid_t                  Handle;
    // The parent handle ID only. No reference is kept.
    _Atomic(uuid_t)         ParentHandle;

    Mutex_t                 SyncObject;

    _Atomic(uuid_t)         JoinTarget;
    UInteger64_t            StartedAt;
    struct Thread*          Children;
    struct Thread*          Sibling;
    _Atomic(int)            State;

    const char*             Name;
    unsigned int            Flags;
    uuid_t                  Cookie;
    ThreadEntry_t           Function;
    void*                   Arguments;
    int                     RetCode;
    size_t                  KernelStackSize;
    size_t                  UserStackSize;

    Context_t*              Contexts[THREADING_NUMCONTEXTS];
    PlatformThreadBlock_t   PlatformData;

    // Completion data supplied to ThreadFork. The copied system call writes its
    // result here and wakes the userspace waiter before calling ThreadExit.
    OSAsyncContext_t* SyscallContext;

    // Pending signals are added to a saved userspace context on system call
    // return, or by a callback on the target core if it is already in userspace.
    ThreadSignals_t Signaling;
} Thread_t;

/**
 * @brief Marks an ended thread FINISHED, wakes joiners and releases its
 * scheduler reference. Called only by ThreadingAdvance, CpuCoreEnterInterrupt and
 * CpuCoreIdleStep.
 *
 * Preconditions: runs with interrupts disabled on a core marked as handling an
 * interrupt (InterruptSetActiveStatus), and must not block. With that mark a wake
 * on an idle core cannot switch away in the middle. The thread is STOPPED or
 * TERMINATING, and ThreadingAdvance has decided that it may be ended. It is in
 * no run queue, and its stack is no longer in use on any core. The caller passes
 * an existing scheduler reference. Do not use the thread after this call without
 * a separate reference. A final release queues cleanup on the handle janitor.
 *
 * A JoinTarget reference that is still recorded is released here as well. This is
 * a safeguard. A thread in ThreadJoin is in kernel code, so it is not ended before
 * ThreadJoin has released that reference itself.
 *
 * @param threadId The thread to finish.
 */
void
ThreadingFinish(
    _In_ uuid_t threadId);

#endif //__VALI_THREADING_PRIVATE_H__
