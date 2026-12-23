# Kernel thread lifecycle

Status: implemented, 2026-11-11. Since 2026-12-22 a thread is no longer stopped in
the middle of kernel code (stage 1 of
[thread-end-design.md](../../docs/thread-end-design.md)). Tests on the development
host cover state changes, exit requests, the places where a thread may end and
delayed stack cleanup. Stage 2 of the design added a test on the booted system. It
covers `ScThreadExit` and the system call return path of marked threads. The completion
of a forked system call still has no test there.

A thread's state says whether it can run or has finished. Its global handle also
has a reference count. Each reference keeps the thread record allocated until
its user releases it, so a thread can be FINISHED while another thread is still
reading its exit code through `ThreadJoin`.

`ThreadExit` requests exit of the calling thread and never returns.
`ThreadTerminate` requests exit of another thread. Both process attached children
as well. The scheduler, the CPU interrupt code and the idle loop call
`ThreadingFinish` after the thread's stack is unused. That step wakes joiners and
releases the scheduler's reference. Final resource cleanup runs later on the
handle janitor, the kernel thread responsible for freeing resources whose last
reference has been released.

The implementation is in [threads.c](threads.c). Public calling rules are in
[threading.h](../include/threading.h), and internal state and scheduler cleanup
are declared in [private.h](private.h).

## States

Use the named states when testing `Thread_t::State`. RUNNING has value zero,
and INITIALIZING is declared last, so numeric order and boolean tests do not
describe the order of execution.

```mermaid
stateDiagram-v2
    [*] --> INITIALIZING: ThreadCreate or ThreadFork
    INITIALIZING --> RUNNING: __MarkThreadReady
    INITIALIZING --> TERMINATING: Parent termination reaches the child list
    INITIALIZING --> [*]: Creation failed, __AbortThreadCreation
    RUNNING --> TERMINATING: __RequestTermination
    TERMINATING --> STOPPED: End of ThreadExit
    TERMINATING --> FINISHED: ThreadingFinish, in user code or before the first run
    STOPPED --> FINISHED: ThreadingFinish
    FINISHED --> [*]: Last reference released, janitor runs __DestroyThread
```

| State | Meaning | Set by |
|---|---|---|
| INITIALIZING | The record is being built. An ID may already exist, but public operations treat the thread as unavailable. | `ThreadFork`, `__InitializeDefaultsForThread` |
| RUNNING | The thread can execute. This also covers time spent queued or blocked in a wait. | `__MarkThreadReady` |
| TERMINATING | Exit was requested and `RetCode` is stored. The thread may still run kernel code. | `__RequestTermination` |
| STOPPED | The thread has reached the end of `ThreadExit` and holds nothing of the kernel. Its stack may still be in use. | `ThreadExit`, by the thread itself |
| FINISHED | The thread cannot run again and its stack is unused. Joiners can read `RetCode`. | `ThreadingFinish` |

Keep state writes in these routines. Creation initializes the field, then
`__MarkThreadReady` replaces INITIALIZING only. If a parent termination request
has already marked the child TERMINATING, the creator keeps that state and
still queues the thread so the scheduler can finish it.

`__RequestTermination` requires the thread's `SyncObject` mutex. It replaces
RUNNING or INITIALIZING and reports the previous state. An existing TERMINATING,
STOPPED or FINISHED state is left unchanged. `ThreadingFinish` requires TERMINATING
or STOPPED before it sets FINISHED. Only `ThreadExit` sets STOPPED, and only for the
calling thread. That store needs no lock, as the thread holds nothing at that point.

## Creating and looking up a thread

`CreateGlobalHandle` gives a new thread its first reference. While setup is in
progress, a failed allocation is handled by `__AbortThreadCreation`. Before a
handle exists, that function calls `__DestroyThread` directly. After registration,
it releases the handle and leaves cleanup to the janitor.

Once the creator queues the thread, the first reference becomes the scheduler
reference. The thread can run on another core immediately. It can even finish
and disappear from lookup before `ThreadCreate` returns its ID to the caller.
The output ID adds no reference.

A global thread ID identifies a record. Process permissions are checked
separately. For example, `ThreadJoin` requires the caller and target to share a
memory group, the process-wide data identified by `GroupGlobalHandleID` in their
memory spaces. `ScThreadSignal` makes the same check before calling `SignalSend`.
The kernel's `ThreadTerminate` performs no process relationship check, so its
caller must decide whether ending that target is allowed.

Callers must keep the record valid while using a returned `Thread_t*` or a
pointer inside it, since these accessors add no reference. A temporary
`AcquireGlobalHandle` reference must be paired with `ReleaseGlobalHandle` after
use. The current thread already has its scheduler reference.

## Requesting exit

Call `ThreadExit(code)` from a non-idle thread in thread context. It can block
while taking child-list mutexes. It requests the exit of attached children, stores
its own code and state, and then sets STOPPED as its last step. After that it
yields, then waits for a scheduling interrupt if the yield returned without
a switch. It cannot return to its caller.
The kernel entry wrapper, `ScThreadExit` and the copied-system-call completion
path in [entry.c](../api/entry.c) use this operation.

`ThreadTerminate(id, code)` also runs in thread context and can block while it
walks the attached children, keeping a temporary reference to the target until
that work is done. The caller's own ID returns
`OS_EINVALPARAMS`, a missing or INITIALIZING target returns `OS_ENOENT`, and an
idle target returns `OS_EPERMISSIONS`. A successful request returns before the
target is necessarily FINISHED.

Both operations walk children before marking the parent. Each newly marked
thread gets the supplied code. An earlier request keeps its exit code and its
child list is not visited again. The wait of a blocked target is broken, so it can
leave the kernel and end. An INITIALIZING child waits for its creator
to queue it. If the calling thread is itself below the target in the child list,
it can be marked TERMINATING by that walk. It then ends like any other marked thread.

### Where a marked thread ends

A thread in state TERMINATING is called a marked thread here. Stopping it in the
middle of kernel code would leave that work half done. It could hold a mutex, or
have taken a waiter off a list without queuing it. So `ThreadingAdvance` only ends a
marked thread at a safe point, where it holds nothing of the kernel:

1. It was interrupted in user code.
2. It has not run yet (`ContextActive` is NULL), or it is about to enter user code
   for the first time (`THREADING_TRANSITION_USERMODE` is set).
3. It is STOPPED, so it has reached the end of `ThreadExit`.

Anywhere else the thread is handled like a RUNNING thread. Its state is saved, it is
queued again, and it goes on when it is selected. The one difference is that its wait
is broken at every switch, as for a thread with a pending signal. The request
and a block can cross each other on two cores, and the next switch then breaks
that wait. A later wait of the same system call is broken too.

A broken wait returns `OS_EINTERRUPTED`. The system call returns early, and
`SyscallHandle` ends the thread with `ThreadExitIfRequested`. It calls this function
twice:

- Before the handler. A thread that was marked in user code does not start another
  call.
- After the handler, before the result is stored and signals are added.

A thread that `ThreadFork` created is in its parent's child list, so it can be marked
like any other child. It resumes in the kernel, so it runs on even if it was marked
before its first run. `SyscallHandle` reports the completion of its call to
userspace and then ends it. The second check comes after that step, or a job could
wait forever for the completion.

A marked thread that returns to user code from an exception, such as a handled page
fault, is not checked there. It ends at the next timer interrupt in user code.

A kernel wait loop on behalf of a system call must leave on `OS_EINTERRUPTED` when
the calling thread is marked. Otherwise the thread never gets back to
`SyscallHandle`. `ThreadJoin` does this. `MutexLock` waits again, because the thread
needs the mutex to go on. A kernel thread makes no system calls. If it is marked, it
ends when it returns from its function or calls `ThreadExit`.

## Joining and detaching

`ThreadJoin(id, &code)` waits for FINISHED, then copies the target's exit code.
The output must be writable. Self-join and a target with no parent return
`OS_EINVALPARAMS`. An INITIALIZING or missing target returns `OS_ENOENT`, and
threads in different memory groups return `OS_EUNKNOWN`.

The joiner records its target reference in `JoinTarget`, and clears the field and
releases the reference before it returns. If its own exit is requested, it leaves
the wait and returns `OS_EINTERRUPTED`. `ThreadingFinish` also releases a reference
that it finds in `JoinTarget`. That is a safeguard, because a joiner is in kernel
code and is not ended before `ThreadJoin` has returned.

The futex wait checks `State` before sleeping and only blocks if it still has
the value that the joiner just read.
A target that finishes between the read and the wait changes that value, so
the joiner cannot miss completion and sleep after the wake has already happened.

Call `ThreadDetach(id)` as the parent or a thread in the same memory group to
remove the target from its parent's child list and clear `ParentHandle`.
Detach before the parent requests exit if the child must keep running. It does
not undo an existing termination request. New joins fail after the parent ID is
cleared, but a join that already passed that check continues waiting.

## Waiting until the stack is unused

`ThreadingAdvance` runs during the scheduling interrupt. Selecting the next
thread updates the core's current-thread pointer and return context, but the
interrupt return code still uses the outgoing thread's kernel stack for a while.
That stack must remain allocated until the return has completed.

```mermaid
sequenceDiagram
    participant T as Exiting thread
    participant S as ThreadingAdvance
    participant C as CPU core
    participant J as Joiner
    participant H as Handle janitor
    T->>T: ThreadExit requests termination, then sets STOPPED
    T->>S: ArchThreadYield
    S->>C: CpuCoreDeferFinish records outgoing thread ID
    Note over C: Interrupt return still uses the old kernel stack
    C->>C: Next outer CpuCoreEnterInterrupt or CpuCoreIdleStep calls ThreadingFinish
    C-->>J: Set FINISHED and wake waiters
    C->>C: Release JoinTarget if present, then scheduler reference
    Note over J,H: Other references can keep the record allocated
    C-->>H: Queue cleanup if no references remain
    H->>H: __DestroyThread frees resources
```

For the outgoing thread, `CpuCoreDeferFinish` stores the ID in `PendingFinish`.
The scheduler reference stays valid. The next outer interrupt entry, entered while no other interrupt handler is
active on the core, can finish it because the preceding return has already
switched stacks. Nested entries leave `PendingFinish` alone. They may still use
the old stack. Each core has one pending slot. It is cleared before finishing.

When another thread runs next, its time slice timer brings that interrupt soon.
An idle core with no sleep deadline has no timer set, and its next interrupt can
be minutes away. So the idle loop looks at the slot too: `CpuCoreIdleStep`
finishes a waiting thread before each halt. The idle thread has its own stack.
Interrupts stay off from that check until the halt, because an interrupt in
between could end another thread and return to the idle loop after the check.
`ArchProcessorIdle` then turns them on in a way that loses no interrupt.

The idle loop marks the core as handling an interrupt during the finish. Without
the mark, waking a joiner on the same core would switch to it at once, and the
rest of the finish would wait until the core is idle again.

No core is using the stack of a thread taken from a run queue. If that thread is
marked and at a safe point, `ThreadingAdvance` calls `ThreadingFinish` immediately and
selects another thread. This also covers a child marked TERMINATING before it first
ran.

Call `ThreadingFinish` only from these scheduler, interrupt and idle paths. The
thread must be TERMINATING at a safe point or STOPPED, absent from all run queues and
no longer using a stack on any core. It sets FINISHED, wakes all joiners, releases `JoinTarget` if present,
and releases the scheduler reference. The function must not block. Code that
needs the record afterwards must hold a separate reference.

## References and resource cleanup

| Reference | Added by | Released by |
|---|---|---|
| Scheduler | `CreateGlobalHandle` during creation | `ThreadingFinish`, or `__AbortThreadCreation` if setup fails |
| Join target | `ThreadJoin`, recorded in the joiner's `JoinTarget` | The joiner on return. `ThreadingFinish` as a safeguard |
| Signal delivery | `SignalSend` before queuing the signal | `__DeliverSignal` on the target core, including when the target has begun terminating. `SignalSend` itself if the thread's signal message is already on its way |
| Temporary thread use | Termination, detach, relationship checks, signal permission checks, memory inspection and parent lookup during cleanup | The operation that added it, after its last use |

The parent-child list adds no handle references. The parent's mutex protects
its links. Before freeing a child record, `__DestroyThread` removes it from that list by
taking the parent mutex without holding the child's mutex, following the same
parent-before-child order used by recursive termination.

The last reference release makes the ID unavailable to further lookup and
queues `__DestroyThread` on the handle janitor. Cleanup removes the scheduler
object and stacks, releases the memory space reference, and frees the remaining
thread resources. This happens outside the interrupt that marked the thread
FINISHED, so cleanup can wait for the parent's mutex.

`ThreadExit` must not add a reference to itself. It already has the scheduler
reference, and it will never return to release an additional one.

Signal delivery uses a separate callback reference that can last beyond
`SignalSend`, since `TxuMessageSendStored` queues the callback before sending an
interrupt to the remote core. Even if the interrupt send reports an error, the
callback stays queued and must release that reference if it runs later. Releasing
it in the sender as well could leave the callback pointing at a freed thread.

The message for the remote core is stored in the thread, so a signal never fails
for lack of a free message. `MessageState` says whether it is on its way. The
sender that changes the state from IDLE to SENT sends the message, and its
reference travels with it. It does both with interrupts off. A sender that is
switched out in between would hold back every later signal of the thread until it
runs again. This holds for a marked sender too, which now finishes both steps.

A sender that finds SENT has already queued its signal. It sends nothing,
releases its own reference and returns `OS_EOK`, because the coming callback
handles every queued signal. The callback sets the state to IDLE before it looks
at the queue, so a later signal sends the message again. A signal sent on the
thread's own core needs no message. That path leaves the state alone, as the
message may still be in the queue of the core.

A signal frame is written to the thread's user stack with
`MemorySpaceTryCopyToUser`, so the thread's memory space must be the active one.
The callback only writes the frame when the target thread is the current thread
on its core. Otherwise the signal stays queued, and `ThreadingAdvance` writes the
frame when it selects the thread to return to userspace. A system call that
returns writes any queued frames as well. If another thread holds the mapping
lock, the signal stays queued until the next of these points. A queued signal
whose stack is not writable userspace memory is dropped and logged.

A hardware trap writes its frame to the thread's signal stack. If that stack is
not writable userspace memory, the handler cannot run, and returning to the
faulting instruction would only trap again. The exception handler then calls
`ThreadExit(EXIT_FAILURE)`. A trap from userspace runs in the thread's own
context, so it can take the mutexes that `ThreadExit` needs.

## Known gaps

After the last reference is released, a late join cannot recover the exit code
because the ID is already unavailable, even if the janitor has not freed the
record yet.
Check 4 in [thread_identifier_test.c](../../testing/arm64-kernel/thread_identifier_test.c)
checks the resulting `OS_ENOENT`. Keeping finished threads until they are joined
or detached remains undecided.

Children added after a thread was marked TERMINATING are not covered by that
request. A repeated request returns before visiting the child list again. A marked
thread completes the system call it is in, so a call that creates a thread can still
add one.

A marked thread that waits in `MutexLock` is made ready at every switch, so it tries the
mutex and yields in a loop. It stays in its scheduler queue while it does. If the thread
that holds the mutex waits in a lower queue of the same core, it may only run when the
scheduler moves all threads up, every 5 seconds. Every thread that needs the mutex waits
that long. `thread_end_boot.py` showed delays of more than 25 seconds on AArch64
([thread-end-design.md](../../docs/thread-end-design.md), "A marked thread that waits for
a kernel mutex").

## Tests

Run from the repository root:

```sh
bash testing/arm64-kernel/test_thread_lifecycle.sh
```

The script builds four test programs and runs them under `qemu-aarch64`.
[thread_identifier_test.c](../../testing/arm64-kernel/thread_identifier_test.c)
checks exit requests, join and detach, partial creation cleanup, child-list
removal and signal references.
[thread_lifecycle_test.c](../../testing/arm64-kernel/thread_lifecycle_test.c)
checks scheduler selection and the handoff to `CpuCoreDeferFinish`.

[thread_end_test.py](../../testing/thread_end_test.py) runs the real
`ThreadingAdvance`, `ThreadExit`, `ThreadJoin` and `SyscallHandle` on the host, with a
stack for every modeled thread. It checks where a marked thread ends, that its kernel
code runs to the end, and that a timer tick at any point of `ThreadExit` never ends a
thread that holds its mutex. With `--mutation-check` it breaks each rule in a copy of
the source and requires the test to fail.

[cpu_finish_test.c](../../testing/arm64-kernel/cpu_finish_test.c) runs the real
`CpuCoreDeferFinish` and `CpuCoreEnterInterrupt`. It checks that a pending thread
is finished once at the next outer entry, that nested entries leave it alone,
and that the slot is cleared before `ThreadingFinish` runs.
[cpu_idle_finish_test.py](../../testing/cpu_idle_finish_test.py) runs
`CpuCoreIdleStep` on the host and raises an interrupt at every point of it.
[thread_context_test.c](../../testing/arm64-kernel/thread_context_test.c) checks
that copying an ARM64 kernel stack maps all reserved pages and adjusts the saved
stack addresses in the new context.

These checks use replacements for parts of the kernel. They do not verify the
entry and return code of a system call on each architecture, real interrupt timing,
a request that crosses a block on two real cores, or the known gaps above.

[thread_end_boot.py](../../testing/thread_end_boot.py) boots the system on QEMU with a
test program that ends parent threads while their children sleep, wait on a futex, join,
make system calls, run in user code or wake a futex. It checks that every child can be
joined with the exit code of the request, that none returns to user code, and that a
thread waiting for a marked waker is not lost. It uses the real entry and return code of
AMD64 and AArch64 on several cores. The place where a mark meets a thread is left to
timing, and forked system calls are not covered. BUILDING.md describes the runs under
"Ending threads on QEMU".
