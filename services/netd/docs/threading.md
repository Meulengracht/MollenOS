# Threads and locks

[Documentation index](README.md)

This page lists the threads of netd, what each shared object is protected by,
and how work moves from one thread to another. The header comments of the
source files keep the rules of their own file and point here for the whole
picture. Every statement below was checked against the code it links to.

## Terms

| Term | Meaning |
| --- | --- |
| Job | A unit of work of the userspace scheduler in libos ([job.h](../../../librt/libos/include/os/usched/job.h)). A job has its own stack. When it waits on a usched mutex, other jobs can run. |
| Execution unit | An OS thread that runs jobs ([xunit.c](../../../librt/libos/uthreads/xunit.c)). A detached job gets an execution unit of its own. Other jobs share the pool. |
| C11 thread | On Vali, `thrd_create` queues an ordinary job in the pool ([thread.c](../../../librt/libc/threads/thread.c)). |
| Hook | A function of the `NetworkAdapterRegistryHooks_t` table that the adapter registry calls. In production the stack installs the hooks of the bridge. |
| Hook side | The code of the bridge that runs inside a hook. |
| Stack worker | The job that drives the adapter sessions and runs the packet stack (`NetworkRuntimeWorkerMain` in [worker.c](../runtime/worker.c)). It reads the driver messages in a pass (`NetworkAdapterRegistryRunMessage`) and visits the ports after it (`NetworkAdapterRegistryEndPass`), both in [registry.c](../adapters/registry/registry.c). |
| Work source | One kind of work of a worker: a function that tells if an item is ready and one that runs one item ([scheduler.h](../stack/base/util/scheduler.h)). |

## The threads of netd

| Code | Kind | Started by | What it runs |
| --- | --- | --- | --- |
| Gracht server loop | Pool job | `__crt_service_init` in [service.c](../../../librt/libcrt/service.c) | Waits on the server and client descriptors. The `sys_device` events of [main.c](../main.c) run inline here. Each one hands a small record to the stack worker and returns, see [How work crosses threads](#how-work-crosses-threads). |
| `sys_socket` handlers | One pool job per message | `gracht_worker_pool_dispatch` in [dispatch_vali.c](../../../librt/libgracht/runtime/dispatch_vali.c) | The socket RPC handlers of [manager.c](../sockets/manager.c). The handlers of two messages can overlap. |
| `sys_netconfig` handler | One pool job per message | The same | `sys_netconfig_get_interface_invocation` in [netconfig.c](../netconfig.c). It waits for the stack worker, see [How work crosses threads](#how-work-crosses-threads). |
| Service start | Pool job | `usched_xunit_main_loop` in [service.c](../../../librt/libcrt/service.c) | `ServiceInitialize` in [main.c](../main.c). It starts the socket manager and the runtime. The runtime initializes the registry, creates the stack, installs the hooks of the stack and then starts the worker. |
| Socket monitor | C11 thread | `NetworkManagerInitialize` | `SocketMonitor` in [manager.c](../sockets/manager.c). It moves the data of local sockets, and hands the events of Internet sockets to their domain: sends to the stack, results of bind and connect, and the release of a closed socket. |
| Stack worker | Detached job | `NetworkRuntimeStart` | Each round runs a pass of the stack or a step of its shutdown. The pass also reads the messages of the drivers. The round then attaches drivers, sends the requests of the sessions and advances each session that changed. |
| Acceptance test thread | C11 thread | [ipc_test.c](../../../testing/netadapter/ipc_test.c), [virtio_ipc_test.c](../../../testing/netadapter/virtio_ipc_test.c), [hardware.c](../../../testing/ethernet/hardware.c) | Test builds only. Installs its own hooks and calls the registry. Every call is made by the stack worker, and the thread waits for it ([registry_worker.h](../../../testing/netadapter/registry_worker.h)). A build with one of the two adapter suites starts the stack without its hooks (`NetworkRuntimeStart(false)`), since the registry has one set of hooks ([main.c](../main.c)). The stack then has no interface. |

`NetworkRuntimeStop` runs on whatever job calls it. Only the host tests call
it today. It asks the worker to stop and waits. It never calls the registry.

netd never calls `usched_xunit_set_count`, so the pool has one execution
unit. The pool jobs above then share one OS thread and switch when one of them
waits. Do not build on that. The pool size can change, and the jobs switch at
every wait, so treat each job as a thread of its own.

## Shared objects

### Adapter registry

| Object | Who touches it | Protection |
| --- | --- | --- |
| `g_adapters`, `g_nextInstanceId`, `g_hooks` ([registry.c](../adapters/registry/registry.c)) | Every `NetworkAdapterRegistry*` function | None needed. Only the stack worker calls them while it runs, see below. |
| Each `NetAdapterSession_t` session (`NetAdapter*`) | The same | The same. The session core has no lock either, see [session.h](../adapters/session/session.h). |
| `g_eventSet` and the per-port Gracht clients | Stack worker | The set is the one of the runtime. Only the worker waits on it, and only `NetworkAdapterRegistryEndPass` adds and removes clients, so the set changes only between two waits. |
| `g_changedPorts` | Every call that leaves work for a port sets its bit. A visit clears it. | None needed. Every call is made in a pass, and the marked ports are visited after that pass. |
| `g_sessionPorts`, `g_dueAt`, `g_messagePort`, `g_nextMessagePort` | Stack worker | None needed |
| `g_initialized` | Set once by `NetworkAdapterRegistryInitialize`, read by every call | Written before the stack worker starts and before the device service is subscribed |

The registry has no lock. It had one until 2026-12-27, from the time when its worker
was a job of its own (stage 5 of [one-worker-design.md](one-worker-design.md)). The
rule that took its place:

> While the stack worker runs, only the stack worker calls the registry.

Another thread hands the worker a function that makes the call
(`NetworkRuntimeCallWorker`). One caller is left without a worker: the thread that
starts the runtime, before the worker exists.

netd does not check the rule at run time. The joined host test does
([stack_adapter_test.c](../../../testing/net/stack_adapter_test.c)). It looks at the
thread of every public call, and it fails when a hook calls the registry. Its run
with ThreadSanitizer finds a registry that two threads use.

How long the worker spends on the ports:

- A driver message is one work item of a pass and part of the measured pass.
- After the pass the worker visits the ports whose bit is set in `g_changedPorts`,
  and the ones whose time in `g_dueAt` has come (`__VisitPort`). A visit ends by
  storing the next time of its port (`__EntryDeadline`), and
  `NetworkAdapterRegistryNextDeadline` gives the earliest of them, or "now" if a bit
  is set.
- One visit sends at most `NET_ADAPTER_REQUEST_BUDGET` (16) requests, runs the hooks
  they cause and attaches at most one driver.
- The timers and the other work of the stack wait for all visits of a pass.
  `NetworkAdapterRegistryEndPass` returns the time that they took. The latency report
  of [worker.c](../runtime/worker.c) shows the longest one as "longest end of a pass".
  The clock is read once for it, after the last visit. A pass without a visit does not
  read it.
- `NetworkAdapterRegistrySetHooks` replays every port in one call, before the worker
  starts. `NetworkAdapterRegistryRemove` closes every port of a device in one work
  item.

### Adapter hooks

Every place that calls a hook:

| Hook | Called from | Runs on |
| --- | --- | --- |
| `State` | `__AttachPendingPort` (a new driver, a replacement, or the reattach after a failed session), and `NetAdapterSetState` while a message is read or a request is built | Stack worker |
| `State` | `NetAdapterStart`, through `NetworkAdapterRegistrySetRunning` | Stack worker, in a command. In netd only the acceptance tests call it. |
| `Transmitted`, `State` | `NetAdapterDriverEnded`, through `NetworkAdapterRegistryRemove`, after `Removed` of the same port | Stack worker, in the command of a device event ([main.c](../main.c)) |
| `Link` | `NetAdapterLinkChanged` while a message is read | Stack worker |
| `Removed` | `__RemovePort` from `NetworkAdapterRegistryRemove` | Stack worker, in the command of a device event ([main.c](../main.c)) |
| `Removed` | `__RemovePort` from `__RemovePortsBeyond` in `__UpdatePort`, when a replacement driver has fewer ports, and from `__UpdatePort` when the driver has no such device | Stack worker |
| `ReceivePacket` | `NetAdapterDeliverReceive` while a message is read | Stack worker |
| `Transmitted` | `NetAdapterReleaseLease`: completions, `NetAdapterCancelQueued` on stop, and the close of a session | Stack worker |
| `State`, `Link`, `Removed` | Replay in `NetworkAdapterRegistrySetHooks` (`__ReplayPort`), in that order for each port | The job that installs the hooks. In production that is the service start, in `NetworkRuntimeStart`, before the worker exists. No port exists then. A suite installs its hooks in a command, on the stack worker. |

`NetworkAdapterRegistryDiscover`, `Close`, `TxAcquire`, `TxSubmit`, `TxCancel`,
`RxRelease` and `Snapshot` call no hook.

The rule that holds:

> Every hook runs inside a call of the registry, on the thread of that call. While
> the stack worker runs, that is the stack worker. So two hooks never run at the same
> time, and a hook never runs at the same time as a call of another thread.

A hook must not call the registry or a session itself. It runs while its session is
in the middle of a step, and the call would change the session under that step.
Nothing stops such a call. The lock used to make it hang.

`ReceivePacket`, `Transmitted` and most `Link` and `State` hooks run in a pass,
inside the work item that reads a driver message. The `Removed`, `Transmitted` and
`State` hooks of a device removal run in a pass too, inside the command of the device
event. The others run after the pass, inside `NetworkAdapterRegistryEndPass`. The four
registry functions that the stack calls in a pass (`RxRelease`, `TxAcquire`,
`TxSubmit`, `TxCancel`) make none, so no hook ever runs while a protocol or the
bridge is in the middle of its own work.

### Bridge

The bridge ([bridge.h](../stack/wire/bridge/bridge.h), [bridge-private.h](../stack/wire/bridge/bridge-private.h))
belongs to the stack worker. Its hooks run there too, or on the job that starts the
runtime before the worker exists. So a hook never meets another function of the bridge,
and nothing but the state is atomic.

| Field | Written by | Read by | Protection |
| --- | --- | --- | --- |
| Port entries | Hooks, and the worker functions of the bridge | The same | None needed |
| Receive records and their lists | The same | The same | None needed |
| Transmit records and the list of their results | The same | The same | None needed |
| `TxOpenRecord`, `TxFree` | Stack worker | Stack worker | None needed |
| `State` of the bridge | Stack worker, on a stop and on a fault | Stack worker, and the thread of `NetworkRuntimeStop` through `NetBridgeIsFaulted` while the worker runs | Atomic that holds an `enum NetBridgeState` |
| `Worker` counters | Hooks, and the worker functions of the bridge | `NetBridgeGetStats`, on the worker | None needed |

The lists of the bridge are index lists
([indexlist.h](../stack/base/util/indexlist.h)). Adding a record to one cannot fail:

| List | Added by | Taken by |
| --- | --- | --- |
| `Lifecycle` | `State`, `Link`, `Removed` hooks. The `Queued` flag keeps a port entry from being added twice. | The lifecycle source |
| `RxReady` | `ReceivePacket` hook | The receive source |
| `RxFree` | The return source | `ReceivePacket` hook |
| `RxDropped`, `RxDroppedRetry` | The receive source, and the return source after a return that failed for now | The return source |
| `TxAdapterResults` | `Transmitted` hook. The state `RESULT_READY` keeps a record from being added twice. | The result source |

The four receive lists share one array of links. A receive record is in the one list
that its state names, or in none, so it has to leave a list before it is added to
another.

A result of the adapter is only taken for a transmit record in the state `SUBMITTED`.
The generation in the cookie, the device, the port and the instance must be those of
the record. Any other result is counted (`TxHooksStale`) and ignored, and so is a
second result while the first one waits (`TxHooksDuplicate`). `TxSubmit` calls no
hook, so a result never comes before its commit has returned.

### The stack and its tables

The stack (`NetCore_t`, [core.h](../stack/core/core.h)) and everything it holds
belong to the stack worker. That covers the packet context, the interface,
route and address tables, the output engine, the timers, the Ethernet
dispatcher, the scheduler and the protocol modules. There are three
exceptions:

- `NetworkRuntimeStart` creates the stack and adds its modules before it
  queues the worker.
- `NetworkRuntimeStop` destroys the stack after it has joined the worker.
- `NetCoreSubmit` and `NetCoreWakeWorker` may be called from any thread.

### Command queue and submit gate

The command queue ([command-queue.h](../stack/core/command-queue.h)) has many
producers and one consumer. Any thread submits and the stack worker takes. Each
cell has a sequence number that says whose turn it is. A full queue returns
`OS_EBUSY`.

`NetCoreSubmit` enters `SubmitGate` before it touches the queue and leaves it
as its last step. Shutdown closes the gate and waits until it is empty, so no
submitter can publish a command after that. The device events of
[main.c](../main.c) and the interface query of the runtime submit
`NET_COMMAND_CALL`. The other command types are only used by the host tests.

### Internet sockets

The layer ([inet-private.h](../stack/api/inet/inet-private.h)) takes no lock. Its
functions in [inet.h](../stack/api/inet/inet.h) may be called from any thread. The
stack worker runs its work source and the UDP and TCP functions of its sockets.
No function may be called for a socket during or after `NetInetSocketClose` of
the same socket, because its record can get a new socket from then on.
`g_socketExecution` gives the socket manager this order. Every caller must have
stopped before the stack is destroyed. A call can still use the memory of the
layer after the worker has released its socket, and the stack does not wait for
it.

| Object | Written by | Read by | Protection |
| --- | --- | --- | --- |
| `State` of a socket record | See the first table below | Every function | Atomic, release and acquire. An open, a close and the shutdown of the stack use sequentially consistent ordering. |
| Setup fields: kind, key, pipes | The opener, before it stores `OPEN` | Both | Published by the store of `OPEN` |
| Request slot (`Request`): a bind, connect or listen and its result | The caller writes the request, the worker the result. See the second table below. | Both | Atomic `State` in the slot, release and acquire |
| `State` of the layer | See the third table below | `NetInetSocketOpen` and the worker | Atomic, sequentially consistent |
| `PublishedLocal`, `PublishedPeer` | Worker | `NetInetSocketGetAddress` | One atomic per address, stored with release and loaded with acquire ordering. A call reads only one of them. |
| `LastError` | Worker | `NetInetSocketTakeError` | Atomic exchange |
| `Broadcast` (SO_BROADCAST) | Any thread (`NetInetSocketSetBroadcast`) | `NetInetSocketGetBroadcast`, and the worker, which gives it to UDP when it changed | Atomic, relaxed. The datagram that needs it reaches the worker later through `ReadyMask`. |
| `ReadyMask` | Any thread sets a bit (`NetInetSocketSendReady`, a request, a close, a shutdown, an incoming connection that was opened or refused), the worker too | Worker takes the whole mask | Atomic or and exchange |
| `CreditMask` | Any thread sets a bit (`NetInetSocketReceiveCredit`) | Worker takes the whole mask | Atomic or and exchange |
| `ShutdownRequests` | Any thread sets bits (`NetInetSocketShutdown`), and marks the socket in `ReadyMask` after that | Worker takes them after it took the mark | Atomic or and exchange |
| `Listener` | Worker, before it stores `INCOMING` | `NetInetSocketNextIncoming`, and the worker when a listener closes | Published by the store of `INCOMING`. The caller compares it again after it took the record. |
| UDP socket, TCP socket and stream state, held datagram, pipe state, `TakenMask`, `TakenCreditMask`, `WaitMask`, `NotifyMask`, counters | Worker | Worker | None needed |
| Send pipe contents | Client writes | Worker reads | The libds streambuffer functions |
| Receive pipe contents | Worker writes | Client reads | The libds streambuffer functions |

The three tables say who stores each state and how. A compare and exchange is
used where two threads can want the state, and only one of them gets it. A plain
store is an atomic store by the one thread whose turn it is.

Who may touch a socket record, by its `State`:

| State | Stored by | Whose turn it is | Next state |
| --- | --- | --- | --- |
| `FREE` | Worker, when it frees the record. `NetInetSocketOpen`, when it gives the record back because the stack shuts down. Both plain. | Nobody's. Any opener takes it, and so does the worker for a new incoming connection. | `OPENING` |
| `OPENING` | The thread that takes the record, by compare and exchange. An opener and the worker take it from `FREE`, `NetInetSocketOpenIncoming` from `OFFERED`, and the worker from `INCOMING` when the listener closed. | That thread. It fills in the record. | `OPEN`, `INCOMING` on the worker, or `FREE` |
| `INCOMING` | Worker, plain | Nobody's. A caller of `NetInetSocketNextIncoming` takes it, or the worker when the listener closes. | `OFFERED`, or `OPENING` and then `FREE` |
| `OFFERED` | `NetInetSocketNextIncoming`, by compare and exchange from `INCOMING` | The caller that got the connection. One call opens or refuses it. | `OPENING` or `REFUSED` |
| `REFUSED` | `NetInetSocketRefuseIncoming`, by compare and exchange from `OFFERED`. `NetInetSocketNextIncoming`, plain, when the connection it took belongs to another listener. | Worker. It drops the connection in TCP. | `FREE` |
| `OPEN` | The opener, plain | The worker for its own fields, any thread for the atomics. The request slot has its own state. | `CLOSING` |
| `CLOSING` | `NetInetSocketClose`, or the worker when the stack shuts down. Both by compare and exchange from `OPEN`. The loser of two closes gets `OS_ENOENT`. | Worker. No reference resolves to the record. | `FREE` |

Who may touch the request slot, by its `State`:

| State | Stored by | Whose turn it is | Next state |
| --- | --- | --- | --- |
| `IDLE` | `NetInetSocketTakeResult` after it read the result, and the thread that sets up the record. Both plain. | Nobody's. A caller of bind, connect or listen takes it. | `PREPARING` |
| `PREPARING` | That caller, by compare and exchange from `IDLE`. Any other caller gets `OS_EBUSY` until the slot is `IDLE` again. | The same caller. It writes the request. | `QUEUED` |
| `QUEUED` | The same caller, plain. It marks the socket in `ReadyMask` after that. | Worker. It runs the request before it looks at the send pipe. | `READY`, or `PENDING` for a connect that waits for its handshake |
| `PENDING` | Worker, plain. `NetInetSocketOpenIncoming`, plain, before it stores `OPEN`. | Worker. The end of the handshake ends it. | `READY` |
| `READY` | Worker, plain, after it wrote the status. Only while it finds the record `OPEN`. | The caller. `NetInetSocketTakeResult` reads the result. | `IDLE` |

`QUEUED`, `READY` and `IDLE` are stored with release ordering, and the other side
loads the state with acquire ordering before it reads the slot. The first state of
a new socket is published by the store of `OPEN` instead. A request of a
closed socket ends with its record. If it is still `QUEUED`, it never runs.

The state of the layer (`enum NetInetState`):

| State | Stored by | What it means |
| --- | --- | --- |
| `ACCEPTING` | `NetInetAdd`, before the worker starts | Sockets can be opened. |
| `QUIESCING` | Worker, once, in `Quiesce` of the layer. Plain. | No socket is opened any more, and the worker closes every socket. |

`Quiesce` stores `QUIESCING` first and then moves every `OPEN` record to
`CLOSING`. Another thread can be inside `NetInetSocketOpen` at that moment, so
the open looks at the state of the layer twice:

- After it took the record. If it sees `QUIESCING`, it gives the record back and
  returns `OS_ENOTCONNECTED`.
- After it stored `OPEN`. If it sees `QUIESCING`, it marks the socket. The worker
  closes every `OPEN` socket that it serves in this state.

Each side stores its own state and then loads the other one, with sequentially
consistent ordering. At least one of them therefore sees the other, and no record
is left behind. `NetInetSocketOpenIncoming` does not look at the state, because it
always marks its socket.

The worker may use the pipes of a socket from `NetInetSocketOpen` until it calls
the `Released` hook of the socket manager. A close stores `CLOSING` and then marks
the socket in `ReadyMask`. When the worker serves the record, it clears the other
bits of the socket and closes the UDP or TCP socket. The record of a datagram
socket is freed at once, and `Released` runs right after that. The record and the
pipes of a stream socket stay until TCP has sent the last bytes and the peer
acknowledged them, or until the connection failed. `Released` can therefore come
long after the close. A connect that still waits for its handshake is closed with
a reset.

The libds functions trust the shared header of a pipe, so a hostile client can
stall the worker or make it write outside the mapping. That is an accepted risk, and `local.c` has
the same exposure on the socket monitor.

### Runtime

| Field of `g_runtime` ([runtime.c](../runtime/runtime.c)) | Who touches it |
| --- | --- |
| `State` | Atomic. Start sets `RUNNING`. Stop sets `STOPPING`, `WORKER_JOINED` and `STOPPED`. The worker reads it and sets `CLOSING` and `WORKER_DONE`. |
| `Core`, `Job` | Written by start before the worker is queued, and by stop after the worker is joined |
| `EventSet`, `Wake` | Written by the first start before the worker is queued. The registry and its ports use them too, so they stay open until netd exits, and a later start uses the same ones. |
| `LastClock` | Stack worker only, through `NetworkRuntimeReadClock` |

An interface query ([interfaces.c](../runtime/interfaces.c)) is a request record
on the heap. `g_queryLock` protects its state, and the state says who frees it:

| State | Set by | Who frees the request |
| --- | --- | --- |
| `PENDING` | The waiting job, before the submit | The waiting job, if the submit is refused |
| `DONE` | Stack worker, after it has written the answer | The waiting job |
| `ABANDONED` | The waiting job, when its 5 seconds are over | Stack worker, when it gets to the command |

The answer itself is written and read without the lock. The worker writes it
before it sets `DONE`, and the waiting job reads it only after it saw `DONE`.
`g_queryLock` and its condition `g_queryDone` are shared by all queries and are
never destroyed. A lock inside the request could be freed by the waiting job
while the worker is still releasing it.

### Wake events

| Event | Waiter | Who signals it | Longest sleep without a signal |
| --- | --- | --- | --- |
| `g_runtime.Wake` ([worker.c](../runtime/worker.c)) | Stack worker | `NetworkRuntimeWakeWorker`: the `Wake` function of the stack configuration, which `NetCoreWakeWorker` calls, and `NetworkRuntimeStop`. The adapter registry does not signal it. Its calls run on the worker, which visits the marked ports before it sleeps. The hooks of the bridge do not signal it either, see [below](#how-work-crosses-threads). | 100 ms (`__RECOVERY_WAIT_NANOSECONDS`), or the next deadline of the stack or of a port if that is sooner |

It is a reset event (`eventd` with `EVT_RESET_EVENT`). A signal stays set
until the worker reads the event, so a signal sent before the worker starts to
wait is not lost.

The worker has one event set. It holds the wake event and the Gracht client of
each port that has a session, so a driver message ends the sleep as well.
`__AttachPendingPort` adds a client and `__FinishClose` removes it.

The worker sleeps no longer than until the earliest time at which a port has work
without an event. `NetAdapterNextDeadline` in
[request-scheduler.c](../adapters/session/request-scheduler.c) gives the time of a
session: a retry, an ACK, a drain, a poll or an RX refill. `__EntryDeadline` in
[registry.c](../adapters/registry/registry.c) adds the attach delay and the time
that clears the reattach delay. Code that compares a new time with `now` must
add it to one of the two. A call or a message that changes a session must also mark
its port (`NetworkAdapterRegistryMarkPort`), or the worker does not look at it.
The safety net for a time or a mark that was forgotten is a visit of every port with
a session once per second (`NET_ADAPTER_VISIT_MILLISECONDS`).
`NetworkAdapterRegistrySetHooks` and `TxAcquire` mark nothing, because they leave
the worker nothing to do.

### Socket manager

`g_socketExecution` in [manager.c](../sockets/manager.c) is a recursive
`mtx_t`. It protects the socket tree, the runnable queue and each socket from
lookup to last use. The socket RPC handlers and the socket monitor take it. It
is recursive because accepting a local connection creates and pairs a socket
through the manager functions, and because the Internet domain destroys a
released socket through them. Take it before the `SyncObject` of a socket.
The socket manager never calls the adapter registry. It calls the stack only
through [inet.h](../stack/api/inet/inet.h), from
[internet.c](../sockets/domains/internet.c), with `g_socketExecution` held.

The Internet domain record of a socket belongs to `g_socketExecution` too.
The hooks of the layer run on the stack worker and touch none of it. Each
makes one `OSNotificationQueuePost` on the handle of its socket: `IOSETIN`
for received datagrams, which only client I/O sets subscribe to, `IOSETCTL`
for every other event such as the result of a bind or connect, and `IOSETSYN`
when the stack has released a socket. The monitor gets the last two through its
set and handles them under the lock. An Internet socket stays in the socket tree
and the set after its final reference is gone, until `IOSETSYN`. Only then are
its pipes and record freed.

## What code inside another part may do

| Code | Runs on | May | Must not |
| --- | --- | --- | --- |
| Adapter hook | Stack worker, inside a call of the registry | Touch preallocated records, add a record to a list | Block, wait, call `NetworkAdapterRegistry*` or `NetAdapter*` (the session is in the middle of a step), take a netd lock. The bridge hooks also never allocate or parse a packet. |
| Bridge backend operations | Stack worker | Call `NetworkAdapterRegistry*` | Be called from a hook |
| Protocol module functions ([module.h](../stack/core/module.h)) | Stack worker. `Destroy` runs where the stack is destroyed. | Use the stack and its services | Block or wait. Only `WakeWorker` may be called from another thread. |
| Hooks of the Internet sockets (`Notify`, `Released`) | Stack worker | Post an event on the socket handle (`OSNotificationQueuePost`) | Block, take `g_socketExecution`, touch the socket or its domain record, call the layer |

Lock order:

- `g_socketExecution` before the `SyncObject` of a socket.
- The Internet domain calls `inet.h` with `g_socketExecution` held, and with the
  `SyncObject` too when a destroy disconnects an Internet socket. The layer takes
  no lock, and its hooks take none either, so these calls add nothing to the
  order.
- `g_queryLock` is taken with no other lock held, and nothing is called with it
  held except the wait and the wake-up of `g_queryDone`. The stack worker can
  only wait for a job that checks or changes the state of a request.
- The adapter registry takes no lock. A new path that needs two of these locks must
  add its order here first.

## How work crosses threads

A received frame:

1. The driver message ends the sleep of the stack worker. The adapter source of the
   next pass ([adapters.c](../runtime/adapters.c)) reads it, one message per item. It
   reads none while the list `RxReady` has fewer than 40 free places: 39 for the most frames
   that one message can report, and one for the frame the stack took last, whose
   record comes back a round later.
2. The session calls `ReceivePacket`, which is `NetBridgeOfferRx`. It checks the state
   of the bridge, and that the port entry accepts packets from this instance. It takes
   a record from `RxFree`, fills it and adds it to `RxReady`. With no free record it
   returns false, and the adapter counts a drop.
3. The receive source of the stack worker ([ingress.c](../stack/core/ingress.c))
   takes the record, imports the buffer as a packet without copying it and
   hands the packet to the Ethernet dispatcher.
4. When the last view of the packet is released, the packet layer queues the
   buffer for return. The return source ([rx.c](../stack/wire/bridge/rx.c)) calls
   `NetworkAdapterRegistryRxRelease`, which marks the port. The record goes back to
   `RxFree`.
5. The worker gives the buffer back to the driver after the pass, when it visits the
   port.

A transmitted frame and its result:

1. On the stack worker, `NetBridgeTxBegin` ([tx.c](../stack/wire/bridge/tx.c))
   checks the binding, stores the adapter identity in a transmit record and
   calls `NetworkAdapterRegistryTxAcquire`. A refusal goes back to the sender
   at once, and no frame waits in the bridge.
2. The sender writes the frame into the slot through the frame object and
   calls `NetBridgeTxCommit`, all within the same work item. The commit
   calls `NetworkAdapterRegistryTxSubmit`, which marks the port, and sets the
   record to `SUBMITTED`. A submit that fails
   is reported to the sender by the return value, and its slot is cancelled.
3. After the pass the worker sends the batch to the driver, with every other frame
   that the pass made for this port, and later it reads the completion. The session calls `Transmitted`, which is
   `NetBridgeOnTransmitted`. It checks the record, stores the status, sets the
   record to `RESULT_READY` and adds it to `TxAdapterResults`. A device removal does
   the same in a command, and a stop or a driver that ended in the visit of the port
   after a pass. None of them can happen before step 2 has set `SUBMITTED`, because
   they all run on one worker.
4. The result source ([tx-results.c](../stack/wire/bridge/tx-results.c)) hands the result
   to the completion function that the sender named in the commit, and frees
   the record. The result of an IP packet goes straight to the protocol that
   sent it, and that of a link frame to `LinkFrameResult`.

An IP packet whose neighbor is not known yet takes a detour before step 1.
`NetOutputSend` ([output-send.c](../stack/routing/output/output-send.c)) writes the
frame into a packet block and leaves it with the neighbor cache. The stack worker
runs steps 1 and 2 for it when the answer arrives, inside the call that learns the
address. The completion of the packet runs in every case on the stack worker,
and it must not send.

An adapter state change:

1. A `State`, `Link` or `Removed` hook runs in one of the places listed
   above.
2. The hook stores the newest values in the port entry and adds the entry to the
   `Lifecycle` list, unless it is there already. A physical removal also sets the flag
   `RemovalWaits`.
3. The lifecycle source ([lifecycle.c](../stack/core/lifecycle.c)) takes the entry out
   of the list, reads its values, updates the interface table and tells the modules. A
   burst of changes is read as one, because only the newest values are kept. A removal
   that waits is applied first, also when the values already describe a new instance.
   The worker then clears the flag (`NetBridgeFinishRemoval`). It leaves the flag set
   when the interface could not be removed, so the next event tries again.
4. For an instance that is gone, the worker asks the bridge to give the port
   entry back (`NetBridgeReleasePort`). The bridge frees it at once. While the
   interface exists or received buffers are held it keeps the request, and frees the
   entry after a later pass ([ports.c](../stack/wire/bridge/ports.c)). A new report
   ends a request that waits.

No hook wakes the worker. A report, a received frame and a transmit result all come on
the worker itself:

- In a pass, from a driver message or a device event. The other sources take them
  in the same round, or the pass reports that it has more work.
- After the pass, when the worker visits the ports (`NetworkAdapterRegistryEndPass`).
  Only `State`, `Link`, `Removed` and `Transmitted` hooks run there. The pass is over by
  then and may have reported no more work, so the lifecycle source and the result
  source are due at once while their lists hold an entry (`__LifecycleNextDeadline`,
  `__TxResultNextDeadline`). The worker asks for the deadline before it sleeps.

A command from another thread:

1. The thread calls `NetCoreSubmit`. It enters the submit gate, puts the
   command in the queue, wakes the stack worker and leaves the gate.
2. The command source ([command-handlers.c](../stack/core/command-handlers.c)) runs
   the command on the stack worker and reports the result to the completion
   function of the command.

A device event, from the Gracht server loop:

1. The handler in [main.c](../main.c) puts the device and the driver into a small
   allocated record and calls `NetworkRuntimeCallWorker`, which submits a
   `NET_COMMAND_CALL`. It does not wait, and an event has no answer.
2. The stack worker calls `NetworkAdapterRegistryDiscover` or
   `NetworkAdapterRegistryRemove` and frees the record. The call marks the port, and
   the end of the same pass visits it.

The server loop hands over all events and the queue keeps their order, so a removal
never passes the discovery before it. If the queue is full (256 commands), if there
is no memory, or if the runtime does not run, the event is lost and logged as an
error. The handler then frees the record.

A query for an interface, from the `sys_netconfig` handler:

1. The handler job calls `NetworkRuntimeNextInterface`. It allocates a request,
   submits a `NET_COMMAND_CALL` for it and waits on `g_queryDone`. The deadline
   is 5 seconds from then, on the monotonic clock. Only this job waits, and the
   other jobs of the pool go on.
2. The stack worker copies the interface, its configuration and the time into the
   request, sets `DONE` and wakes the waiting jobs. It sends no message itself.
3. The handler job takes the answer, frees the request and replies.

A full queue answers `OS_EBUSY` at once. After 5 seconds the handler sets
`ABANDONED`, logs a warning and answers `OS_ETIMEOUT`. The worker frees that
request later. Every accepted command runs, also in a shutdown, so none is lost.

A bind, connect or listen of an Internet socket is not a command. It waits in the
request slot of its socket, as described below.

A datagram from a send pipe:

1. The client writes the datagram into the send pipe and posts `IOSETOUT` on
   the socket handle.
2. The thread that gets the event calls `NetInetSocketSendReady`, which sets
   the bit of the socket in `ReadyMask` and wakes the worker if the bit was
   clear.
3. The work source of the layer takes the mask, reads datagrams of the socket
   and hands each to UDP with its payload still in the pipe. UDP copies it into
   the adapter slot, or into a packet if it has to wait, and the packet in the
   pipe is ended at once.

A received datagram goes from UDP straight into the receive pipe on the
worker. At the end of the pass, `OnPassEnd` of the layer calls `Notify` once
for each socket that received datagrams in it, and the hook posts `IOSETIN`.

A bind or connect of an Internet socket:

1. The RPC job holds `g_socketExecution`. The domain defers the Gracht message
   and calls `NetInetSocketBind` or `NetInetSocketConnect`. The call takes the
   request slot of the socket, writes the request, stores `QUEUED` and marks the
   socket in `ReadyMask`.
2. The stack worker serves the socket and runs the request
   (`NetInetRunRequest` in [control.c](../stack/api/inet/control.c)). It stores
   the status and then `READY`, and the `Notify` hook posts `IOSETCTL` on the
   socket handle.
3. The socket monitor gets the event, takes `g_socketExecution`, takes the
   result with `NetInetSocketTakeResult`, publishes the peer of a connect in
   the send pipe and answers the deferred message.

The steps below are built in the layer. The socket manager uses them from
stage T5 of TCP on ([tcp-design.md](tcp-design.md)).

Bytes of a stream socket:

1. The client writes into the send pipe, and `NetInetSocketSendReady` marks the
   socket, as for a datagram. The work source tells TCP, which reads the pipe at
   the end of the pass. The bytes stay in the pipe until the peer acknowledged
   them. The acknowledgment gives the room back and wakes a sleeping writer.
2. TCP copies received bytes straight into the receive pipe and wakes a sleeping
   reader. `OnPassEnd` calls `Notify` once for each socket.
3. After a read that made enough room, `NetInetSocketReceiveCredit` sets the bit
   in `CreditMask`. The work source tells TCP, which sends the new window at the
   end of the pass.

The shutdown of a stream socket:

1. `NetInetSocketShutdown` sets the direction bits in `ShutdownRequests` and
   marks the socket in `ReadyMask` after that. The order matters: the worker
   takes the mark first and must then find the bits.
2. The work source ends the send pipe and tells TCP, or ends the receive pipe
   and reports `NET_INET_EVENT_ENDED`.

An incoming connection:

1. TCP reports it on the stack worker. The layer puts it into a free socket
   record, stores the listener and then `INCOMING`, and calls `Notify` for the
   listener. Without a free record it refuses the connection.
2. `NetInetSocketNextIncoming` searches the records and takes one of its listener
   to `OFFERED`. It compares the listener again after that, because the record
   may have been used again between the look and the exchange.
3. The caller makes the pipes and calls `NetInetSocketOpenIncoming`, or it calls
   `NetInetSocketRefuseIncoming`. Both mark the socket in `ReadyMask`.
4. The work source gives TCP the pipes, or refuses the connection in TCP and
   frees the record.
5. The end of the handshake is stored as the result of the new socket.
   `Notify` reports `NET_INET_EVENT_ACCEPTABLE`.

The close of an Internet socket:

1. The final-reference cleanup runs on the monitor. The domain answers a
   waiting bind or connect with `OS_ECONNABORTED` and calls
   `NetInetSocketClose`, which stores `CLOSING` and marks the socket in
   `ReadyMask`. The socket stays in the tree and the set.
2. The stack worker closes the UDP socket, frees its record and calls the
   `Released` hook, which posts `IOSETSYN`. For a stream socket it closes the TCP
   socket, and the rest of this step waits until TCP needs the pipes no more. A
   listener also gives up its connections that are still `INCOMING`.
3. The monitor gets the event and destroys the socket, with its pipes.

A wake-up of the stack worker:

1. A thread calls `NetworkRuntimeWakeWorker`, the `Wake` function of the
   stack configuration (`NetCoreConfig_t`), through `NetCoreWakeWorker`. It writes
   the reset event.
2. When a pass reports more work, the worker runs the next pass at once.
   Otherwise it waits until the event, a driver message, the next deadline of the
   stack or of a port, or 100 ms, whichever comes first, and reads the event to
   reset it. Each round visits the ports that need it after its pass.
3. If the write fails, the 100 ms wait still finds the work. The failure is not
   counted.

## Stopping

Three mechanisms exist. Each is used where it fits, and they are kept apart.

| Mechanism | Where | What it guarantees |
| --- | --- | --- |
| Gate ([gate.h](../stack/base/util/gate.h)) | `SubmitGate` of the stack | Entering and closing are single steps on one atomic. A thread is either counted when the closer looks, or it finds the gate closed and stays out. Closed and empty means nobody is inside and nobody can get in. |
| Atomic state of the bridge | `State` (`enum NetBridgeState`) | Any state but `NET_BRIDGE_ADMITTING` makes `NetBridgeTxBegin` refuse new frames with `OS_ENOTCONNECTED` and `NetBridgeOfferRx` refuse received ones. The state waits for nobody. That is enough because frames are only begun and offered on the stack worker, which also stops the bridge. A fault keeps every record and is never replaced by a stop. |
| State of the Internet socket layer | `State` (`enum NetInetState`) | `Quiesce` of the layer sets `NET_INET_QUIESCING` and moves every open socket to `CLOSING`. The worker closes them in the passes that follow. An open at the same moment is refused or its socket is closed too, see [Internet sockets](#internet-sockets). The state waits for nobody. `IsIdle` of the layer returns false until every record is free. |

The order of `NetworkRuntimeStop` ([runtime.c](../runtime/runtime.c)):

1. The caller moves the state from `RUNNING` to `STOPPING` and wakes the stack
   worker.
2. The worker calls `NetCoreShutdown` until it returns `OS_EOK`. Each call
   closes the submit gate, stops bridge admission and cancels the frames that have not reached an adapter. The first
   call also tells the output engine, which refuses packets from then on, and
   then every module to quiesce. ARP ends the frames that wait for a neighbor. Each
   call then runs passes until nothing is left to do locally. The passes read the
   driver messages, and the worker visits the ports after each call, so results and
   buffers still come and go.
3. The stack is idle when the submit gate is drained, every module is idle, no
   command waits, the bridge holds no record and no packet is in use. A faulted bridge
   can keep records forever. The worker then stays in this step, with the hooks installed
   and the ports open, and goes on serving the drivers.
4. The worker clears the hooks and calls `NetworkAdapterRegistryClose` for every open
   port ([worker.c](../runtime/worker.c)). That also drops drivers that wait to attach.
   The state becomes `CLOSING`.
5. The worker goes on with its rounds, which send the requests to close and read the
   answers. It leaves when `NetworkAdapterRegistryNextOpenPort` finds no open port: every
   session has ended or is quarantined. It leaves after 4 seconds in any case
   (`__CLOSE_TIMEOUT_NANOSECONDS`), with one warning that names the ports that are still
   open. The state becomes `WORKER_DONE`.
6. Meanwhile the caller polls the state for up to 5 seconds. If time runs out it returns
   `OS_EBUSY` and leaves everything in place. It logs an error if the bridge is faulted and
   the stack is not idle, and a warning otherwise. The worker goes on, and a later call
   continues.
7. The caller joins the worker. The state becomes `WORKER_JOINED`.
8. The caller destroys the stack (`NetCoreDestroy`), and frees `ifconfig`
   (`NetIfconfigDestroy`) once that succeeds. The state becomes `STOPPED`. If the stack
   refuses to be freed, both the stack and `ifconfig` stay alive, the call returns
   `OS_EBUSY` and a later call tries again.

The event set and the wake event stay open after a stop. A port keeps its client in the
set when it is quarantined, was open at the end of the 4 seconds, or closed while
somebody still holds one of its packets. Nobody talks to the drivers until the runtime is
started again. The worker of that run goes on with a port that was still closing. A
closed port gets a new session only when its driver is announced again. Only host tests
stop the runtime today.

A driver gets one request to close, and the session repeats it if no answer comes, as for
every close. After three attempts, one second apart, the session is quarantined. The 4
seconds are enough for that. A session whose `open` has no answer yet can need longer,
since that request must end first.

Stopping admission refuses received frames and new transmits. The other hooks still
store lifecycle changes and results, until step 4 removes the hooks.

## Two kinds of mutex

| Mutex | Used for | Type |
| --- | --- | --- |
| Query lock | [interfaces.c](../runtime/interfaces.c) | `struct usched_mtx`, plain, with a `struct usched_cnd` |
| Socket lock, socket `SyncObject` | [manager.c](../sockets/manager.c), [socket.c](../sockets/socket.c), [local.c](../sockets/domains/local.c) | C11 `mtx_t` |

On Vali the two are one implementation.
[threads.h](../../../librt/libc/include/threads.h) defines `mtx_t` as
`struct usched_mtx`, and `mtx_lock` calls `usched_mtx_lock`. Both need the caller to be a job, since they assert that a
current job exists. Every caller in netd is a job, a C11 thread included. Both
hand the lock to the oldest waiter on unlock.

The host tests differ. There `mtx_t` is the host C library mutex, and the tests
replace the `usched_mtx_*` of the query lock with a pthread mutex (see
[stack_adapter_test.c](../../../testing/net/stack_adapter_test.c)). The handoff
order is therefore not covered by the host tests.
