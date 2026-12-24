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
| Registry lock | `g_lock` in [registry-lock.c](../adapters/registry/registry-lock.c). It protects the adapter registry and every adapter session. |
| Hook | A function of the `NetworkAdapterRegistryHooks_t` table that the adapter registry calls. In production the stack installs the hooks of the bridge. |
| Hook side | The code of the bridge that runs inside a hook. |
| Stack worker | The job that drives the adapter sessions and runs the packet stack (`NetworkRuntimeWorkerMain` in [worker.c](../runtime/worker.c)). |
| Registry worker | The stack worker while it reads a driver message (`NetworkAdapterRegistryRunMessage`) or visits the ports after a pass (`NetworkAdapterRegistryEndPass`), both in [registry.c](../adapters/registry/registry.c). Until 2026-12-23 this was a job of its own. |
| Work source | One kind of work of a worker: a function that tells if an item is ready and one that runs one item ([scheduler.h](../stack/base/util/scheduler.h)). |

## The threads of netd

| Code | Kind | Started by | What it runs |
| --- | --- | --- | --- |
| Gracht server loop | Pool job | `__crt_service_init` in [service.c](../../../librt/libcrt/service.c) | Waits on the server and client descriptors. The `sys_device` events of [main.c](../main.c) run inline here, so `NetworkAdapterRegistryDiscover` and `NetworkAdapterRegistryRemove` run on this job. |
| `sys_socket` handlers | One pool job per message | `gracht_worker_pool_dispatch` in [dispatch_vali.c](../../../librt/libgracht/runtime/dispatch_vali.c) | The socket RPC handlers of [manager.c](../sockets/manager.c). The handlers of two messages can overlap. |
| `sys_netconfig` handler | One pool job per message | The same | `sys_netconfig_get_interface_invocation` in [netconfig.c](../netconfig.c). It waits for the stack worker, see [How work crosses threads](#how-work-crosses-threads). |
| Service start | Pool job | `usched_xunit_main_loop` in [service.c](../../../librt/libcrt/service.c) | `ServiceInitialize` in [main.c](../main.c). It starts the socket manager and the runtime, which initializes the registry, and then connects the stack to the adapters. |
| Socket monitor | C11 thread | `NetworkManagerInitialize` | `SocketMonitor` in [manager.c](../sockets/manager.c). It moves the data of local sockets, and hands the events of Internet sockets to their domain: sends to the stack, results of bind and connect, and the release of a closed socket. |
| Stack worker | Detached job | `NetworkRuntimeStart` | Each round runs a pass of the stack or a step of its shutdown. The pass also reads the messages of the drivers. The round then attaches drivers, sends the requests of the sessions and advances each session that changed. |
| Acceptance test thread | C11 thread | [ipc_test.c](../../../testing/netadapter/ipc_test.c), [virtio_ipc_test.c](../../../testing/netadapter/virtio_ipc_test.c), [hardware.c](../../../testing/ethernet/hardware.c) | Test builds only. Installs its own hooks and calls `NetworkAdapterRegistry*`. A build with one of the two adapter suites starts the stack without its hooks (`NetworkRuntimeConnectAdapters`), since the registry has one set of hooks ([main.c](../main.c)). The stack then has no interface. |

`NetworkRuntimeStop` runs on whatever job calls it. Only the host tests call
it today.

netd never calls `usched_xunit_set_count`, so the pool has one execution
unit. The pool jobs above then share one OS thread and switch when one of them
waits. Do not build on that. The pool size can change, and the jobs switch at
every wait, so treat each job as a thread of its own.

## Shared objects

### Adapter registry

| Object | Who touches it | Protection |
| --- | --- | --- |
| `g_adapters`, `g_nextInstanceId`, `g_hooks` ([registry.c](../adapters/registry/registry.c)), `g_lockStats` ([registry-lock.c](../adapters/registry/registry-lock.c)) | Every `NetworkAdapterRegistry*` function | Registry lock |
| Each `NetAdapterSession_t` session (`NetAdapter*`) | The same | Registry lock. The session core has no lock of its own, see [session.h](../adapters/session/session.h). |
| `g_eventSet` and the per-port Gracht clients | Stack worker | The set is the one of the runtime. Only the worker waits on it, and only `NetworkAdapterRegistryEndPass` adds and removes clients, so the set changes only between two waits. |
| `g_changedPorts` | Every call that leaves work for a port sets its bit, with the lock held. The stack worker clears it after a visit, with the lock held, and reads the mask without the lock. | Atomic. A caller on another thread wakes the worker after it set the bit. |
| `g_sessionPorts`, `g_dueAt`, `g_messagePort`, `g_nextMessagePort` | Stack worker | None needed. A port in `g_sessionPorts` keeps its client until the worker itself destroys it, so the worker asks the client for messages without the lock. |
| `g_wake` | Any caller writes it | The wake event of the runtime, see [Wake events](#wake-events) |
| `g_initialized` | Set once by `NetworkAdapterRegistryInitialize`, read by every call | Written before the stack worker starts and before the device service is subscribed |

The registry lock is a plain `usched_mtx`, so it is not recursive. A job that
takes it twice waits for itself forever.

Hold times and fairness:

- The worker takes the lock once for each driver message, inside a pass, and once
  for each port that it visits after the pass (`__VisitPort`). It gives the lock back
  before the next one. A visit is one worker section in
  `NetworkAdapterRegistryGetLockStats`. A message is not timed there, because it is a
  work item and part of the measured pass.
- Which ports are visited needs no lock: the ones whose bit is set in
  `g_changedPorts`, and the ones whose time in `g_dueAt` has come. A visit ends by
  storing the next time of its port (`__EntryDeadline`), and
  `NetworkAdapterRegistryNextDeadline` gives the earliest of them, or "now" if a bit
  is set.
- Unlock hands the lock straight to the oldest waiting job (`usched_mtx_unlock`
  in [mutex.c](../../../librt/libos/uthreads/mutex.c), `__usched_wait_signal`
  in [scheduler.c](../../../librt/libos/uthreads/scheduler.c)). The worker then
  queues behind that caller for its next port.
- The packet calls of the stack (`TxAcquire`, `TxSubmit`, `TxCancel`,
  `RxRelease`) run on the same job as the worker sections, so they never wait for
  one. They can still wait for a device event of the Gracht server loop.
- One worker section handles one port: at most `NET_ADAPTER_REQUEST_BUDGET` (16)
  outgoing requests, the hooks they cause, and at most one driver attach. A caller
  waits for one such section or for one driver message, plus the callers queued in
  front of it.
- Other holders have no such bound. `NetworkAdapterRegistrySetHooks` replays
  every port in one section, and `NetworkAdapterRegistryRemove` closes every
  port of a device.
- A caller that finds the lock free takes it at once
  (`NetworkAdapterRegistryLock` tries first). Only a wait reads the clock. `NetworkAdapterRegistryGetLockStats`
  reports the waits of callers and the hold times of worker sections, nothing
  else.
- A worker section reads the clock once, at its end. It starts at the last time
  the worker read, unless the worker had to wait for the lock.

### Adapter hooks

Every place that calls a hook:

| Hook | Called from | Runs on |
| --- | --- | --- |
| `State` | `__AttachPendingPort` (a new driver, a replacement, or the reattach after a failed session), and `NetAdapterSetState` while a message is read or a request is built | Stack worker |
| `State` | `NetAdapterStart`, through `NetworkAdapterRegistrySetRunning` | The caller. In netd only the acceptance tests call it. |
| `Transmitted`, `State` | `NetAdapterDriverEnded`, through `NetworkAdapterRegistryRemove`, after `Removed` of the same port | Gracht server loop (device event in [main.c](../main.c)) |
| `Link` | `NetAdapterLinkChanged` while a message is read | Stack worker |
| `Removed` | `__RemovePort` from `NetworkAdapterRegistryRemove` | Gracht server loop (device event in [main.c](../main.c)) |
| `Removed` | `__RemovePort` from `__RemovePortsBeyond` in `__UpdatePort`, when a replacement driver has fewer ports, and from `__UpdatePort` when the driver has no such device | Stack worker |
| `ReceivePacket` | `NetAdapterDeliverReceive` while a message is read | Stack worker |
| `Transmitted` | `NetAdapterReleaseLease`: completions, `NetAdapterCancelQueued` on stop, and the close of a session | Stack worker |
| `State`, `Link`, `Removed` | Replay in `NetworkAdapterRegistrySetHooks` (`__ReplayPort`), in that order for each port | The job that installs the hooks. In production that is the service start, through `NetworkRuntimeConnectAdapters`. |

`NetworkAdapterRegistryDiscover`, `Close`, `TxAcquire`, `TxSubmit`, `TxCancel`,
`RxRelease` and `Snapshot` call no hook.

The rule that holds:

> Every hook runs with the registry lock held. Two hooks never run at
> the same time, and a hook never runs at the same time as another
> `NetworkAdapterRegistry*` call. The thread that runs a hook is not fixed.

Most hooks run on the stack worker. `ReceivePacket`, `Transmitted` and most `Link`
and `State` hooks run in a pass, inside the work item that reads a driver message.
The others run after the pass, inside `NetworkAdapterRegistryEndPass`. The four
registry functions that the stack calls in a pass (`RxRelease`, `TxAcquire`,
`TxSubmit`, `TxCancel`) make none, so no hook ever runs inside another work item. A hook can still run on another thread between two of
these calls: the `Removed`, `Transmitted` and `State` hooks of a device removal
do.

### Bridge

The bridge ([bridge.h](../stack/wire/bridge/bridge.h), [bridge-private.h](../stack/wire/bridge/bridge-private.h))
has two sides: the hook side and the stack worker. Most hooks run on the stack
worker too, but a device removal runs them on another job, so everything below
still holds.

| Field | Written by | Read by | Protection |
| --- | --- | --- | --- |
| Port entry `State`, `InstanceId` | Hook side | Hook side | Registry lock |
| Port entry `Device`, `Port`, `Published*`, `RemovalRevision` | Hook side | Both | `Revision` of the port entry |
| Port entry `Queued` | Hook side sets, stack worker clears | Both | Atomic |
| Port entry `LiveRecords` | Hook side adds, stack worker subtracts | Both | Atomic |
| Port entry `ReturnFailedInstance`, `ReleaseRevision` | Stack worker sets, hook side clears when it frees the entry | Both | Atomics |
| Receive record | Hook side until it pushes the index to `RxReady`, then the stack worker until the index is back on `RxFree` | | The ring that carries the index |
| Transmit record `Identity` | Stack worker writes generation and phase, hook side sets the result flag | Both | Atomic |
| Transmit record `Device`, `Port`, `InstanceId` | Stack worker, before it publishes the `SUBMITTING` phase | Both | Atomics, ordered by `Identity` |
| Transmit record `AdapterStatus` | Hook side, before it pushes `TxAdapterResults` | Stack worker | The ring |
| Other transmit fields, `TxOpenRecord`, `TxFree`, `Worker` counters | Stack worker | Stack worker | None needed |
| `State` of the bridge | Stack worker on stop, either side on a fault | Stack worker, and `NetworkRuntimeStop` through `NetBridgeIsFaulted` | Atomic that holds an `enum NetBridgeState` |
| `RxGate` | `NetBridgeOfferRx` enters and leaves, stop and fault close it | Stack worker checks it | Gate |
| `Hook` counters | Hook side | `NetBridgeGetStats` | Relaxed atomics |

The rings ([ring.h](../stack/base/util/ring.h)) carry record indices between one producer
and one consumer:

| Ring | Producer | Consumer |
| --- | --- | --- |
| `Lifecycle` | `State`, `Link`, `Removed` hooks | Stack worker |
| `RxReady` | `ReceivePacket` hook | Stack worker |
| `RxFree` | Stack worker | `ReceivePacket` hook |
| `RxDropped`, `RxDroppedRetry` | Stack worker | Stack worker |
| `TxAdapterResults` | `Transmitted` hook | Stack worker |

A producer on the hook side can be a different job each time. That is
safe, since the registry lock lets only one in at a time and orders each one
after the one before.

Three more mechanisms:

- The receive gate (`RxGate`) counts the `ReceivePacket` hooks that are
  inside `NetBridgeOfferRx`. Once it is closed and empty, no hook can still
  take a receive record.
- The `Revision` of a port entry is odd while the hook side writes new
  values. The stack worker copies the values and keeps the copy only if the
  revision was even and the same before and after (`__ReadPublished` in
  [ports.c](../stack/wire/bridge/ports.c)).
- The identity of a transmit record (`Identity`) holds the generation of its
  current use, the phase and a result flag in one atomic. The hook side checks
  the cookie, the phase and the adapter identity, and sets the flag with one
  compare and exchange. A late or repeated result is counted and ignored. When
  Submit fails, the stack worker sets the failed phase with a compare and
  exchange too and reads the flag in the same step. A result on either side of
  that step faults the bridge. The record explains its two states in
  [bridge-private.h](../stack/wire/bridge/bridge-private.h).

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
submitter can publish a command after that. The interface query of the runtime
submits `NET_COMMAND_CALL`. The other command types are only used by the host
tests.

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
| `State` | Atomic. Start sets `RUNNING`. Stop sets `STOPPING`, `UNHOOKED` and `STOPPED`. The worker reads it and sets `DRAINED`. |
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
| `g_runtime.Wake` ([worker.c](../runtime/worker.c)) | Stack worker | `NetworkRuntimeWakeWorker`: the `Wake` function of the stack configuration, which the bridge hooks and `NetCoreWakeWorker` call, and `NetworkRuntimeStop`. Also `Discover`, `Remove`, `TxSubmit`, `TxCancel`, `RxRelease`, `Snapshot`, `SetRunning` and `Close` of `NetworkAdapterRegistry*`, which know it as `g_wake`. | 100 ms (`__RECOVERY_WAIT_NANOSECONDS`), or the next deadline of the stack or of a port if that is sooner |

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
its port (`NetworkAdapterRegistryMarkPortLocked`), or the worker does not look at it.
The safety net for a time or a mark that was forgotten is a visit of every port with
a session once per second (`NET_ADAPTER_VISIT_MILLISECONDS`).
`NetworkAdapterRegistrySetHooks` and `TxAcquire` mark nothing and do not wake the
worker, because they leave it nothing to do.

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
| Adapter hook | Any job that holds the registry lock | Touch preallocated records and atomics, push to its own rings, wake the stack worker | Block, wait, call `NetworkAdapterRegistry*` or `NetAdapter*` (the lock is not recursive), take another netd lock. The bridge hooks also never allocate or parse a packet. |
| Bridge backend operations | Stack worker | Take the registry lock through `NetworkAdapterRegistry*` | Be called from a hook |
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
- No path holds the registry lock while it takes another lock. The registry lock
  is always the innermost lock. A new path that needs two of these locks must add
  its order here first.

## How work crosses threads

A received frame:

1. The driver message ends the sleep of the stack worker. The adapter source of the
   next pass ([adapters.c](../runtime/adapters.c)) reads it, one message per item, with
   the registry lock held. It reads none while `RxReady` has fewer than 40 free
   places: 39 for the most frames that one message can report, and one for the frame
   the stack took last, whose record comes back a round later.
2. The session calls `ReceivePacket`, which is `NetBridgeOfferRx`. It enters
   the receive gate and checks that the port entry accepts packets from this
   instance. It takes a record from `RxFree`, fills it, pushes the index to
   `RxReady` and signals the wake event, which costs one empty round later. With
   no free record it returns false,
   and the adapter counts a drop.
3. The receive source of the stack worker ([ingress.c](../stack/core/ingress.c))
   takes the record, imports the buffer as a packet without copying it and
   hands the packet to the Ethernet dispatcher.
4. When the last view of the packet is released, the packet layer queues the
   buffer for return. The return source ([rx.c](../stack/wire/bridge/rx.c)) calls
   `NetworkAdapterRegistryRxRelease`, which takes the registry lock and signals
   the wake event. The record goes back on `RxFree`.
5. The worker gives the buffer back to the driver after the pass, when it visits the
   port.

A transmitted frame and its result:

1. On the stack worker, `NetBridgeTxBegin` ([tx.c](../stack/wire/bridge/tx.c))
   checks the binding, stores the adapter identity in a transmit record and
   calls `NetworkAdapterRegistryTxAcquire`. A refusal goes back to the sender
   at once, and no frame waits in the bridge.
2. The sender writes the frame into the slot through the frame object and
   calls `NetBridgeTxCommit`, all within the same work item. The commit
   publishes the `SUBMITTING` phase, calls `NetworkAdapterRegistryTxSubmit`,
   which signals the wake event, and sets `SUBMITTED`. A submit that fails
   is reported to the sender by the return value, and its slot is cancelled.
3. After the pass the worker sends the batch to the driver, with every other frame
   that the pass made for this port, and later it reads the completion. The session calls `Transmitted`, which is
   `NetBridgeOnTransmitted`. It checks the record, sets the result flag, pushes
   `TxAdapterResults` and signals the wake event. A device removal does this on
   another job, so it can happen before step 2 has set `SUBMITTED`.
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

1. A `State`, `Link` or `Removed` hook runs on one of the jobs listed
   above.
2. The hook side writes a new revision of the port entry, and `Revision` is
   odd while it writes. It queues the port entry on `Lifecycle` if it is not
   queued yet, and wakes the stack worker.
3. The lifecycle source ([lifecycle.c](../stack/core/lifecycle.c)) clears the
   queued flag, reads a whole copy of the port entry, updates the interface
   table and tells the modules. A burst of changes is read as one, because only
   the newest values are kept.
4. For an instance that is gone, the worker asks the bridge to give the port
   entry back (`NetBridgeReleasePort`). The bridge keeps the request while the
   interface exists or received buffers are held, and finishes it after a
   later pass ([ports.c](../stack/wire/bridge/ports.c)).

A command from another thread:

1. The thread calls `NetCoreSubmit`. It enters the submit gate, puts the
   command in the queue, wakes the stack worker and leaves the gate.
2. The command source ([command-handlers.c](../stack/core/command-handlers.c)) runs
   the command on the stack worker and reports the result to the completion
   function of the command.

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
   stack configuration (`NetCoreConfig_t`). The bridge calls it from its hooks
   (`NetBridgeConfig_t.Wake`), and other threads through `NetCoreWakeWorker`.
   It writes the reset event.
2. When a pass reports more work, the worker runs the next pass at once.
   Otherwise it waits until the event, a driver message, the next deadline of the
   stack or of a port, or 100 ms, whichever comes first, and reads the event to
   reset it. Each round visits the ports that need it after its pass.
3. A write from a bridge hook that fails is counted in `WakeFailures` of the
   bridge and reported once a second. The 100 ms wait still finds the work.

## Stopping

Three mechanisms exist. Each is used where it fits, and they are kept apart.

| Mechanism | Where | What it guarantees |
| --- | --- | --- |
| Gate ([gate.h](../stack/base/util/gate.h)) | `RxGate` of the bridge, `SubmitGate` of the stack | Entering and closing are single steps on one atomic. A thread is either counted when the closer looks, or it finds the gate closed and stays out. Closed and empty means nobody is inside and nobody can get in. |
| Atomic state of the bridge | `State` (`enum NetBridgeState`) | Any state but `NET_BRIDGE_ADMITTING` makes `NetBridgeTxBegin` refuse new frames with `OS_ENOTCONNECTED`. The state waits for nobody. That is enough because only the stack worker begins frames. A fault keeps every record and is never replaced by a stop. |
| State of the Internet socket layer | `State` (`enum NetInetState`) | `Quiesce` of the layer sets `NET_INET_QUIESCING` and moves every open socket to `CLOSING`. The worker closes them in the passes that follow. An open at the same moment is refused or its socket is closed too, see [Internet sockets](#internet-sockets). The state waits for nobody. `IsIdle` of the layer returns false until every record is free. |

The order of `NetworkRuntimeStop` ([runtime.c](../runtime/runtime.c)):

1. The caller moves the state from `RUNNING` to `STOPPING` and wakes the stack
   worker.
2. The worker calls `NetCoreShutdown` until it returns `OS_EOK`. Each call
   closes the submit gate, stops bridge admission (which closes the receive
   gate) and cancels the frames that have not reached an adapter. The first
   call also tells the output engine, which refuses packets from then on, and
   then every module to quiesce. ARP ends the frames that wait for a neighbor. Each
   call then runs passes until nothing is left to do locally. The passes read the
   driver messages, and the worker visits the ports after each call, so results and
   buffers still come and go.
3. The stack is idle when the submit gate is drained, every module is idle, no
   command waits, the bridge holds no record and no packet is in use. The worker then sets `DRAINED` and returns.
4. The caller polls the state for up to 5 seconds. If time runs out it returns
   `OS_EBUSY` and leaves everything in place. A later call continues.
5. The caller joins the worker and clears the hooks.
   `NetworkAdapterRegistrySetHooks` takes the registry lock, so it waits for a
   hook that is running. No hook runs after it returns. The state becomes
   `UNHOOKED`.
6. The caller destroys the stack (`NetCoreDestroy`), frees `ifconfig`
   (`NetIfconfigDestroy`) once that succeeds. The state becomes `STOPPED`. The
   event set and the wake event stay open, because the ports still use them. If the stack refuses to be freed, both the stack
   and `ifconfig` stay alive, the call returns `OS_EBUSY` and a later call
   tries again.

Nobody talks to the drivers once the worker has left, until the runtime is started
again. A driver with an open session gets no answer in that time. Only host tests
stop the runtime today (stage 8 of [one-worker-design.md](one-worker-design.md)).

The receive gate covers only `NetBridgeOfferRx`. The other hooks can still
publish lifecycle changes or results after the worker has left. Those are
freed with the bridge, and step 5 makes sure none is still running when the
bridge goes away.

## Two kinds of mutex

| Mutex | Used for | Type |
| --- | --- | --- |
| Registry lock | [registry-lock.c](../adapters/registry/registry-lock.c) | `struct usched_mtx`, plain |
| Query lock | [interfaces.c](../runtime/interfaces.c) | `struct usched_mtx`, plain, with a `struct usched_cnd` |
| Socket lock, socket `SyncObject` | [manager.c](../sockets/manager.c), [socket.c](../sockets/socket.c), [local.c](../sockets/domains/local.c) | C11 `mtx_t` |

On Vali the two are one implementation.
[threads.h](../../../librt/libc/include/threads.h) defines `mtx_t` as
`struct usched_mtx`, and `mtx_lock` calls `usched_mtx_lock`. Both need the caller to be a job, since they assert that a
current job exists. Every caller in netd is a job, a C11 thread included. Both
hand the lock to the oldest waiter on unlock.

The host tests differ. There `mtx_t` is the host C library mutex, and the tests
replace `usched_mtx_*` with one pthread mutex for each lock (see
[stack_adapter_test.c](../../../testing/net/stack_adapter_test.c)). The handoff
order is therefore not covered by the host tests.
