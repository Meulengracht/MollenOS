# One worker design

[Documentation index](README.md)

Status: implemented. The owner approved N1 to N14 of section 5 and answered section
6 on 2026-12-23. Stage 1 (2026-12-23), stage 2 (2026-12-24), stage 4 (2026-12-26),
stage 5 (2026-12-27) and stages 6, 7 and 8 (2026-12-28) are built, see "As built" under
[stage 1](#stage-1-one-wait), [stage 2](#stage-2-work-source-and-end-of-pass),
[stage 4](#stage-4-every-call-on-the-worker), [stage 5](#stage-5-the-lock-goes),
[stage 6](#stage-6-receive-and-port-entries), [stage 7](#stage-7-transmit) and
[stage 8](#stage-8-clean-up). Of [stage 3](#stage-3-a-send-never-waits), N7 is built and N6
was dropped. Section 2 and the words "today" and "after" in sections 3 and 4 are from
before the work. [threading.md](threading.md) describes the code as it is.

netd has two detached jobs on its data path. The registry worker talks to the
drivers, and the stack worker runs the packet stack. This document makes them
one.

The sources were read on 2026-12-23. The change that lets
`NetworkAdapterRegistryRemove` close a session without its driver
(`NetAdapterDriverEnded`) landed in the tree on the same day and is included.
Statements marked "from memory" were not checked against a source.

## 1. Summary

- The stack worker takes over the drivers. The registry worker goes, and in the
  end the registry lock too.
- The rule that a hook never calls back into a session stays. Frames, results
  and state changes go through plain lists, so one scheduler item stays small.
- Requests to the drivers are sent once at the end of each pass. That gives
  larger batches and fewer IPC messages than today.
- The change removes less code than was estimated. The estimate was 1,800 to
  2,500 lines. A count by function gives a net reduction of 1,100 to 1,500
  production lines (section 3.9). Most of the bridge is not there because of the
  two workers, and it stays.
- Each frame saves the locks, the rings between threads and the wake events.
  Today a frame that arrives alone costs seven lock takes and two wake events.

## 2. Today

### The two loops

| | Registry worker | Stack worker |
| --- | --- | --- |
| Loop | `__WorkerMain` in [registry.c](../adapters/registry/registry.c) | `NetworkRuntimeWorkerMain` in [worker.c](../runtime/worker.c) |
| Waits on | `g_eventSet`: `g_wake` and the Gracht client of each port | `EventSet`: only `Wake` |
| Sleeps until | `__NextDeadline`, at most 1000 ms | `NetCoreGetNextDeadline`, at most 100 ms |
| Work | `__ServicePorts`: up to 16 messages and 16 requests per port | `NetCoreRunPass`: up to 32 items or 50 microseconds |

The registry worker takes `g_lock` once to find the ports with work, once per
port, and once for the next deadline: three takes per wake with one port.

### One received frame

One port, one frame in its own event, both workers asleep:

| Step | Where | Locks | Wake events |
| --- | --- | --- | --- |
| The driver event wakes the registry worker. | `__WaitForWork`, `__FindPortsToService` | 1 | |
| The port is served. The hook takes a record and queues it. | `__ServicePorts`, `NetBridgeOfferRx` in [rx.c](../stack/wire/bridge/rx.c) | 1 | 1 |
| The next deadline is searched. | `__NextDeadline` | 1 | |
| The stack worker dispatches the frame. | `__IngressRunOne` in [ingress.c](../stack/core/ingress.c) | | |
| The buffer goes back. | `__ReleaseToAdapter`, `NetworkAdapterRegistryRxRelease` | 1 | 1 |
| The registry worker wakes again and posts the buffer. | `__ServicePorts`, `NetAdapterNextRequest` | 3 | |
| Sum | | 7 | 2 |

The index of the record crosses two rings, `RxReady` and `RxFree`. That is four
ring operations with three atomic loads or stores each. The bridge adds six
atomic read and write steps: three counters or gate steps on the way in
(`RxOffered`, `NetGateEnter`, `RxAccepted`), `NetGateLeave`, and `LiveRecords`
up and down.

Under load the worker sections cover many frames. What remains per frame is one
lock take (the release), the two rings, the six atomics and two calls that
signal an event. A signal that finds the event already set makes no system call
(`OSEventUnlock` in [event.c](../../../librt/libos/event.c)). One that raises it
makes two: a futex wake and a post to the event set.

### One sent frame

| Step | Where | Locks | Wake events |
| --- | --- | --- | --- |
| Take an adapter slot. | `NetBridgeTxBegin`, `NetworkAdapterRegistryTxAcquire` | 1 | |
| Queue the frame. | `NetBridgeTxCommit`, `NetworkAdapterRegistryTxSubmit` | 1 | 1 |
| The registry worker sends the batch. | `__ServicePorts` | 3 | |
| The completion arrives and the hook reports it. | `NetBridgeOnTransmitted` in [tx-results.c](../stack/wire/bridge/tx-results.c) | 3 | 1 |
| Sum | | 8 | 2 |

The admission of the batch can arrive on its own and then costs three more. The
result crosses the ring `TxAdapterResults`. The identity word of the record is
changed by one store and four compare and exchange steps (`__TakeRecord`,
`__SubmitFrame` twice, the hook, `NetBridgeTxFree`).

### The split does not isolate the stack

The registry worker sends IPC with the lock held (`__HandleMessageRequest` in
[transport.c](../adapters/registry/transport.c)). The stack takes the same lock
for every frame. Until 2026-12-23 a driver that blocked a send therefore
stopped the stack. Since then a send on this link never waits (question Q1).

In `build/e1000e-work/runs/s5-udp-arm64/serial.log` callers waited for the lock
33 of 335 times, for up to 24.8 ms. QEMU emulates the processor there, so the
times say nothing about hardware.

## 3. After

### 3.1 The loop

`NetworkRuntimeWorkerMain` becomes the only loop:

```c
for (;;) {
    busy = NetCoreRunPass(core);               // the stack, and driver messages
    now  = NetworkRuntimeReadClock(runtime);
    NetworkAdapterRegistryEndPass(now);        // attach, send requests, upkeep
    if (!busy) {
        __Wait(earlier of NetCoreGetNextDeadline and NetworkAdapterRegistryNextDeadline);
    }
}
```

Driver messages are read inside `NetCoreRunPass` (section 3.3).
`NetworkAdapterRegistryEndPass` is new (section 3.5).
`NetworkAdapterRegistryNextDeadline` is `__NextDeadline` without the lock. The
new names are proposals.

### 3.2 One wait

The worker waits with one `ioset_wait` on `runtime->EventSet`. The set holds:

- the wake event of the runtime, as today
- the client descriptor of each attached port (`IOSETIN | IOSETLVT`)

The wait ends at the earlier deadline of the stack and the ports, and after 100
ms at the latest (`__RECOVERY_WAIT_NANOSECONDS`). The 1000 ms limit of the
registry goes. Its safety net moves to the end of the pass (section 3.5).

`NetAdapterClientCreate` and `NetAdapterClientDestroy` already take the event
set as an argument. The runtime hands its set to
`NetworkAdapterRegistryInitialize`, and `__AttachPendingPort` and
`__FinishClose` pass it on. Both run on the worker, so the set changes only
between two waits. The event array grows to `NET_ADAPTER_LIMIT + 1` entries.

A busy worker does not wait, so it must see messages without `ioset_wait`. It
asks each client descriptor with `ioctl(iod, FIONREAD)`. `ioset_wait` does the
same for these entries ([ioset.c](../../../librt/libc/compat/ioset.c)). The
answer comes from shared memory, without a system call. It does take the
descriptor table lock of libc.

### 3.3 Driver messages are a work source

One new source, `WORK_ADAPTER`, stands first in `enum __Work` of
[pass.c](../stack/core/pass.c). A message produces frames, results and state
changes, and the sources behind it use them in the same round.

There is one source for all ports. A source per port would need up to 16 slots
in a table of 16, and the scheduler cannot add a source while it runs.

| Part | Content |
| --- | --- |
| `HasWork` | True if an attached port has a message, and the receive list has room for a full one (section 3.4). |
| `RunOne` | One Gracht message of one port: `gracht_client_wait_message` once, then `__GetMessageResult`. |
| `NextDeadline` | None. Times of the sessions belong to the end of the pass. |
| Quota | 16 items per pass. |

The ports take turns, as the modules do with `NextWorkModule` in
[modules.c](../stack/core/modules.c).

The budget changes in meaning. Today each port gets 16 messages per wake. Then
all ports share 16 per pass. A busy pass can end before every port had its turn,
and the next pass goes on with the port that is next. Protocol work is protected
by the scheduler as it is: each source runs at most one item per round, a pass
ends after 32 items or 50 microseconds, and a due timer ends it earlier.

`stack/core` may not include `adapters/registry`
([core_test.py](../../../testing/net/core_test.py) checks that).
`NetCoreConfig_t` therefore gets one field, `Adapters`, a `NetSchedulerSource_t`
that the runtime fills in. The host tests of the stack leave it empty, which the
scheduler already allows.

### 3.4 The hooks

| Hook | Today | After |
| --- | --- | --- |
| `ReceivePacket` | Record, ring, wake | Record, plain list |
| `Transmitted` | Compare and exchange, ring, wake | State check, plain list |
| `State`, `Link`, `Removed` | Write a revision, ring, wake | Write plain fields, plain list |

A hook could call the stack directly now. I recommend against it, for two
reasons that can be checked in the code:

1. One message carries up to 39 records (`BATCH_RECORDS` in
   [netadapter.gr](../../../protocols/contracts/netadapter.gr)). With a direct
   call to `NetEthernetDispatch`, one scheduler item would run the protocols for
   39 frames. Timers and the other sources would wait for all of them.
2. The hooks run in the middle of a session step. `__HandleCompletions` and
   `__HandleAdmission` ([events.c](../adapters/session/events.c)) loop over
   records and call out for each one. `NetAdapterReleaseLease` calls
   `Transmitted` before it gives the slot back. `NetAdapterSetState` calls
   `State` in the middle of a transition. A TCP reply or a DHCP packet sent from
   there would enter the same session through `NetAdapterTxAcquire`.

So the rule stays: a hook only stores its report and returns. It must not call a
`NetworkAdapterRegistry*` or `NetAdapter*` function. The reason changes. Today
the call would wait for a lock forever. Then it would change a session that is
halfway through a step.

The session core does not change, and so its order stays: the new state is
stored before `State` is called, and a result is reported before its slot is
free. The work sources take the reports later, when no session function is
running.

**Receive.** The list `RxReady` holds the frames that wait for the ingress
source. The adapter source reads a new message only while this list has room for
39 more. With 128 records that means at most 89 frames wait. The gate looks at
frames that are not dispatched yet and not at free records. A protocol may hold
a record for a long time, and driver messages must still be read then.

**Transmit results.** `TxAdapterResults` stays as a list. The result source
hands out one result per item, and the sender may begin its next frame there.

**State.** The newest values stay in the port entry of the bridge, and an entry
is in the list at most once. A burst such as INFO, OPEN, PRIME is then one
lifecycle item, as today.

### 3.5 Requests to the drivers

Today a single `NetworkAdapterRegistryTxSubmit` wakes the registry worker, which
can send a batch of one frame. After the change the registry only marks the port
as changed. `NetworkAdapterRegistryEndPass` runs after the pass, and so after
`NetCoreEndModulePass`. TCP sends its acknowledgments in there, and they go out
in the same batch.

For each port that is marked or whose deadline has come, the step does what
`__ServicePorts` does after it has read the messages:

1. `__AttachPendingPort` if a driver waits.
2. `NetAdapterNextRequest` and `__HandleMessageRequest`, at most 16 times.
3. `__UpdatePort`: the log lines, the reattach, the ports of a device and
   `__FinishClose`.

A port with more than 16 requests stays marked. Its deadline is then now, so the
next pass follows without a sleep. A frame waits for the rest of its pass at
most, which is 50 microseconds plus one round. As a safety net the step also
visits every attached port once per second, in case a call forgot to mark one.

Attaching a port creates its client and its pools with system calls
(`gracht_client_connect`, `SHMCreate`). Every interface waits for them once per
attach. I have not measured it.

### 3.6 A send never waits

A send goes through `ipsend` to `IpcContextSendMultiple` in
[ipc.c](../../../kernel/ipc.c). Since 2026-12-23 the client link of a port has
the mode `GRACHT_LINK_VALI_SEND_NO_WAIT`
([client.c](../adapters/registry/client.c)). A send to a full ring fails at
once. It does not wait and reads no clock, and the request is not in the ring.
This answers question Q1.

How likely is a full ring? A driver has 16 KiB (`vali_link_setup` in
[server.c](../../../librt/libgracht/runtime/link/vali-ipc/server.c)). One port
sends at most four batches of about 1,500 bytes, one control request, one ACK
and one drain before it must wait for an answer. That is under 7 KiB. A driver
that reads nothing gets everything again after one second and once more after
two. Its ring is full at about the third attempt. So the case needs a driver
that is stuck, or one with several busy ports.

Such a send is one attempt that returns at once, which is what the loop needs.
The request is then kept:

- `AdapterEntry` gets a pointer `Unsent` to the request. The session keeps the
  request in its own memory, and only the next `NetAdapterNextRequest` changes
  it.
- While `Unsent` is set, the port asks for no new request. It tries again when a
  message of this driver arrives, and after 10 ms.
- The request is dropped when the session is asked to close, unless it is the
  CLOSE itself. It is also dropped after one retry interval of the session (1000
  ms). The session then counts the attempt and sends again, as it does for a
  lost message today. A driver that stays stuck fails the session after three
  attempts, as today.
- A full ring is logged once per port until a send works again.

The client link gives the same error (`EPIPE`) for a full ring and for a driver
that is gone. The port does not need to tell them apart, since the removal of
the device arrives as its own event.

No send can stop the stack this way.

### 3.7 What other threads still bring

| Source | Today | After |
| --- | --- | --- |
| `protocol_device` and `device_update` on the Gracht server loop ([main.c](../main.c)) | Take the registry lock and change the table | One worker command each |
| Socket monitor and RPC jobs | Atomics of [inet.h](../stack/api/inet/inet.h), `NetCoreWakeWorker` | Unchanged |
| Hooks at start | `NetworkAdapterRegistrySetHooks` on the service start job | Installed before the worker starts. No port exists yet, so there is nothing to replay. |
| Acceptance suites | Take the registry lock | Worker commands (section 3.8) |

Discovery and removal use `NET_COMMAND_CALL`. This is the first production use
of the command queue. The runtime gets one function for it,
`NetworkRuntimeCallWorker(function, context)`, which wraps `NetCoreSubmit`.
`main.c` puts the two IDs into a small allocated record, and the function on the
worker frees it. The order of events is kept, since one thread submits them and
the queue is in order.

The queue holds 256 commands. A full one means that the worker has not run for a
long time. The event is then lost and logged as an error, and so it is when the
allocation fails.

The other command types stay without a production user:
`NET_COMMAND_SET_ADMIN_STATE`, the two route types, the two address types and
`NET_COMMAND_REMOVE_INTERFACE`. See Q5.

### 3.8 The registry API and the acceptance suites

| Function | After |
| --- | --- |
| `Initialize` | Stays. Takes the event set and starts no job. Called by the runtime. |
| `Discover`, `Remove`, `SetHooks`, `Snapshot`, `Close` | Worker only |
| `TxAcquire`, `TxSubmit`, `TxCancel`, `RxRelease` | Worker only. They mark the port instead of waking a worker. |
| `GetLockStats`, `WakeWorker`, and every `Lock` and `Unlock` function | Removed |
| `HasMessage`, `RunMessage`, `EndPass`, `NextDeadline` | New, worker only |
| `TestAttach`, `TestFindVirtual` | Stay in test builds, worker only |

The registry lock disappears completely, and with it the `Locked` ending of the
internal names. Nothing outside the worker touches the table or a session.

The suites test the Ethernet drivers on the target without the stack, and they
must keep working in every stage. They are
[ipc_test.c](../../../testing/netadapter/ipc_test.c),
[virtio_ipc_test.c](../../../testing/netadapter/virtio_ipc_test.c) and
[hardware.c](../../../testing/ethernet/hardware.c). They run on a thread of
their own and call the registry from it. What changes for them:

1. A build with a suite starts the runtime. Today `__StartPacketStack` leaves it
   out. The worker must run, since it now drives the drivers.
2. The runtime does not install the hooks of the bridge in such a build. Hook
   installation becomes a separate step, `NetworkRuntimeConnectAdapters`, that
   `main.c` leaves out under the same `#if`. The stack then runs without a port.
   No interface appears, and nothing sends DHCP or ARP.
3. The suites call through a new test header in `testing/netadapter/`. It has
   one wrapper per registry function they use, with the same arguments. A
   wrapper submits a command and waits for it on a C11 condition variable.
   `NetTestRegistrySend` in
   [registry_send.h](../../../testing/netadapter/registry_send.h) uses the
   wrappers too.
4. Their hooks do not change. They run on the worker and only touch atomics and
   their own records. A TX slot is still written by the suite thread, between
   the acquire and the submit. That memory belongs to the caller.
5. `AF_INET` sockets are no longer refused in these builds. They have no
   interface to use.

`hardware.c` is not part of any build today. Only
[hardware_test.c](../../../testing/ethernet/hardware_test.c) compiles it on the
host, and nothing calls `NetworkAdapterRegistryRunHardwareTests`. It gets the
same wrappers, and its host test gets a stand-in for them.

### 3.9 What is left of the bridge

| Part of `stack/wire/bridge` | After |
| --- | --- |
| Port entry: `State`, `InstanceId`, device, port and the `Published*` values | Stays, as plain fields |
| `Revision`, `__PublishBegin`, `__PublishEnd`, `__ReadPublished`, `__PackMac`, `__UnpackMac` | Removed. Nobody can read a half written entry. |
| `RemovalRevision` and `RemovalSeen` of the core | Replaced by one flag: a removal waits to be applied. The core clears it after it has removed the interface, so a failed removal is tried again with the next event. |
| `ReleaseRevision`, `__FreeReleasedPorts` | Removed. The entry is freed at once in `NetBridgeReleasePort` or `NetBridgeReleaseDrainedPorts`. A new report clears a release that waits. |
| `LiveRecords`, `ReturnFailedInstance` | Stay, as plain fields |
| `Queued` and the ring `Lifecycle` | A flag and a `NetIndexList_t` |
| Receive record and its states | Stay |
| Rings `RxReady`, `RxFree`, `RxDropped`, `RxDroppedRetry` | `NetIndexList_t` with one link array. A record is in one of them at a time. |
| Receive gate `RxGate` | Removed. `NetBridgeOfferRx` checks the state of the bridge. |
| Transmit record, its states, the shares per interface, the control reserve, begin, commit, abort, the cancel retry | Stay |
| `Identity` with five phases and the result flag | Replaced by a plain generation. One new state, `RESULT_READY`, says that the result has arrived. |
| `Device`, `Port` and `InstanceId` of a transmit record | Stay, as plain fields |
| `__EndFailedSubmit` and the fault for a result that meets a failed submit | Removed. `NetAdapterTxSubmit` calls no hook, so no result can come before it returns. A result for a record that is not `SUBMITTED` is counted as stale. |
| Ring `TxAdapterResults` | `NetIndexList_t` |
| `NetBridgePushRecord` | Removed. Appending to an index list cannot fail. |
| `NetBridgeWakeWorker`, `Wake`, `WakeFailures`, `__ReportWakeFailures` | Removed. The wake function of the stack stays for sockets and commands. |
| Atomic hook counters | Plain counters |
| Bridge state (admitting, stopped, faulted) | Stays. It remains an atomic while `NetworkRuntimeStop` reads the fault from another thread. |

**Late results.** The identity of an instance stays where it is. The registry
gives each session a new `InstanceId`, and every packet call names it. The
bridge refuses a receive offer of another instance (`NetBridgePortAdmitRx`). The
ingress source looks the binding up by instance. A result must match the
generation, the device, the port and the instance of its record. None of these
checks depends on threads, and none goes.

Expected sizes, counted by function and rounded:

| Files | Today | After |
| --- | --- | --- |
| Bridge, seven files | 3,388 | 2,700 |
| Registry, seven files | 3,182 | 2,750 |
| `ring.c`, `ring.h` | 250 | 0 |
| `runtime.c`, `worker.c`, `backend.c` | 674 | 720 |
| `main.c` | 194 | 230 |
| Sum | 7,688 | 6,400 |

The bridge loses about a fifth. The rest holds records, keeps shares per
interface, retries returns and follows adapters that come and go, which one
worker needs as well.

### 3.10 The backend table

`NetBridgeBackend_t` stays. Its four functions let the host tests of the bridge,
the output engine, UDP, TCP and DHCP run without a registry. It costs one
indirect call per operation.

`backend.c` of the runtime is renamed to [adapters.c](../runtime/adapters.c). It keeps the four
functions and also fills in the adapter work source, because the runtime may
include both sides.

### 3.11 Stop

Only host tests call `NetworkRuntimeStop`. The ordered shutdown stays (Q4), and the
first of the two cases below is built.

**If it stays.** The steps are those of today, on one thread:

1. The caller sets `STOPPING` and wakes the worker.
2. The worker calls `NetCoreShutdown` and then `NetworkAdapterRegistryEndPass`,
   and waits, until the stack is idle. The adapter source runs in the passes of
   the shutdown, so results still arrive and buffers still go back.
3. The worker clears the hooks itself.
4. New: the worker closes every port and serves the registry until no entry has
   a session, or only quarantined ones. Today the registry worker outlives the
   stack and keeps serving the drivers. After the merge nobody would, and a
   driver would hold an open session that nobody answers.
5. The worker leaves. The caller joins it and frees the stack.

Step 4 costs about 60 lines. A faulted bridge never becomes idle, as today.

**If it goes.** `NetworkRuntimeStop`, the states after `RUNNING`,
`NetCoreShutdown`, `NetBridgeStopAdmission` and the submit gate go. That is
about 300 lines in `runtime/`, `core/` and `bridge/`, and `gate.h` with them.
The `Quiesce` and `IsIdle` functions of the modules are more, but they are in
files of other sessions. `NetCoreDestroy` stays, because a failed start uses it.

## 4. What we give up

### Two cores

Today a driver message can be decoded on one core while TCP runs on another.
After the change both run on one. The work that moves to the stack worker, per
message and frame:

- reading the message out of the ring and decoding it
  (`gracht_client_wait_message`), one copy of about 50 bytes per record
- checking it. `__ValidateCompletion` compares each record with all records
  before it, which is 741 comparisons for a full message
- moving the lease and calling the hook
- building the next request and one system call to send it. Requests are sent
  per batch and not per frame

I have no measurement on hardware. A guess for a Cortex-A76 is 1 to 3
microseconds for a frame that comes alone, and well below 1 for a frame in a
full message. At gigabit speed with full frames (81,000 per second) the bad case
would take a quarter of a core and the good case a few percent.

The number can be read before the lock goes.
`NetworkAdapterRegistryGetLockStats` has the total time of the worker sections,
and `NetBridgeGetStats` has the received frames. Stage 1 logs the quotient once
on a board (Q6).

Against this stand the savings: one or two lock takes per frame, up to two event
signals per frame, and records that no longer move between two caches. For small
groups of frames I expect the single loop to be faster. Under a full load in
both directions the split may win.

### A receive flood

| | Today | After |
| --- | --- | --- |
| Who drops first | The bridge, when its 128 records are used. The registry worker keeps reading and drops the rest. | The device, when it has no posted buffer left. |
| Work spent on a dropped frame | The message is decoded and checked, and the buffer is posted again. | None in netd. |
| Where it is counted | `RxRefusedFull` and `RxDropped` | `rx_no_buffer` in the counters of the driver, for the drivers that report it (`EthernetReportReceiveDrop`) |

The reason is the gate of section 3.4. While 90 or more frames wait, no message
is read. The buffers of these frames are not posted again, so the device runs
out of them. The port still answers, because each dispatched frame opens the
gate a little.

A drop inside netd remains possible when protocols hold every record. It is
counted as today.

### Other stacks

- **Linux**, checked in a local copy of 6.8.12 (`net/core/dev.c`). The poll
  function of a driver and the protocols run in one softirq. `net_rx_action` has
  a budget of 300 packets and two jiffies, and one device gets 64 packets per
  poll (`NAPI_POLL_WEIGHT`). A device that uses its whole weight goes back to
  the list, and the others get their turn. This is the model of this design.
  Interrupts stay off for a device while it is polled (from memory), so a flood
  is dropped in the device. Linux can also move the protocol work to another
  core (`get_rps_cpu`, `enqueue_to_backlog`). That queue has a lock and a limit
  of 1000 packets, and drops are counted in `sd->dropped`. So the split exists
  in Linux as an option for hosts with many flows, on top of the single context.
- **lwIP**, from memory. One thread, `tcpip_thread`, runs all protocols, and
  drivers post frames to its mailbox. That is close to netd today, with a queue
  where netd has the bridge.
- **smoltcp**, from memory. The application calls one `poll` function, which
  takes frames from the device, runs the protocols and returns the time of the
  next call. That is close to the loop proposed here.

## 5. Mechanisms

New or changed. Each needs a yes:

| # | Mechanism |
| --- | --- |
| N1 | One event set for the stack worker: its wake event and the client descriptor of each port. |
| N2 | A work source for driver messages, first in the pass, one message per item, 16 per pass, the ports take turns. |
| N3 | A field `Adapters` in `NetCoreConfig_t` that carries this source into the core. |
| N4 | A step at the end of each pass that sends the requests of all ports that changed or are due, and visits every port once per second. It replaces the wake of the registry worker. |
| N5 | The receive gate: no driver message is read while fewer than 39 places are free in the list of waiting frames. Built with 40, see [stage 2](#stage-2-work-source-and-end-of-pass). |
| N6 | A request that could not be sent is kept in the port (`Unsent`) and tried again after 10 ms or at the next message of the driver. **Not built** (decided 2026-12-26, see stage 3). |
| N7 | A send that never waits. Built on 2026-12-23: the kernel does not wait without a deadline, and the port link has the mode `GRACHT_LINK_VALI_SEND_NO_WAIT` (Q1). |
| N8 | `NetworkRuntimeCallWorker`, and device discovery and removal as worker commands. |
| N9 | `NetworkRuntimeConnectAdapters` as its own step, so a build with an acceptance suite runs the worker without the hooks of the bridge. |
| N10 | A test header that runs registry calls on the worker and waits for them. Test code only. |
| N11 | Plain index lists (`NetIndexList_t`, which exists) where the bridge has rings. |
| N12 | The transmit state `RESULT_READY` in place of the atomic identity word. |
| N13 | The flag "removal waits" in place of the removal revisions. |
| N14 | If the ordered shutdown stays: the worker closes all ports before it leaves. |

Removed:

| # | Mechanism |
| --- | --- |
| R1 | The registry worker job, its event set, its wake event and its 1000 ms limit. |
| R2 | The registry lock, its four ways to take it and its statistics (`registry-lock.c`). |
| R3 | The six rings of the bridge, and `ring.c` and `ring.h`. |
| R4 | The revision of a port entry and the repeated read. |
| R5 | The atomic identity of a transmit record, its phases and the two faults that belong to them. |
| R6 | The receive gate `RxGate`. The submit gate of the command queue stays unless Q4 removes it. |
| R7 | The wake from the hooks, its failure counter and its report. |
| R8 | The delayed release of a port entry (`ReleaseRevision`). |
| R9 | The test hooks for two threads in the bridge: `NetBridgeTestAfterDequeue`, `NetBridgeTestAfterSnapshot`, `NetBridgeTestOfferPause`. |

## 6. Open questions

**Q1. How does a send avoid the wait?**
Way a: `IpcContextSendMultiple` treats a deadline that has already passed as "do
not wait" and sets `STREAMBUFFER_NO_BLOCK`. Then the write loop ends before it
can fork. The system call keeps its arguments. The Gracht link gets a setting
that passes such a deadline.
Way b: the write loop learns about `OS_EFORKED`. Every service profits, but a
send of netd can still take 1 ms. Way c: no kernel change.
Recommendation: way a for this work, and way b as its own task, because the
drivers and other services have the same defect. The loop works with all three.
Answered on 2026-12-23: way a, with the mode of the link
(`GRACHT_LINK_VALI_SEND_NO_WAIT`) in place of a passed deadline. The kernel never
waits in a send without a deadline. The defect is gone for the drivers and the
other services too.

**Q2. Should netd stop reading, or read and drop, when frames pile up?**
Recommendation: stop reading (N5). Reading on would spend the only worker on
frames that are thrown away. The price is that the results and control replies
of that port wait behind at most 89 frames.

**Q3. Should the acceptance suites use worker commands, or keep the lock in test
builds?**
Recommendation: worker commands (N9, N10). A lock that exists only in test
builds would test code that production does not run.

**Q4. Does the ordered shutdown stay?**
Nothing in production uses it. Recommendation: decide it before stage 8. Until
then the stages keep it working, because the host tests use it to check for
leaks.
Answered on 2026-12-28: it stays, with N14.

**Q5. Do the unused command types stay?**
[configuration-design.md](configuration-design.md) keeps them on purpose,
although `NET_COMMAND_CALL` can do the work of each. Recommendation: leave them
alone in this work.

**Q6. Is a measurement on a board needed before the lock goes?**
Up to stage 4 the old split can be put back with little work. After stage 5 it
cannot. Recommendation: yes, run stage 2 on a Pi 4 or a CM5 with a load in each
direction, and compare with the tree of today. No runner in the tree measures
throughput, so this needs a small test tool or the user's own.
Answered on 2026-12-27 with a run on a CM5
([throughput_peer.py](../../../testing/net/throughput_peer.py)). The two images only
differ in netd: the one with two workers, and stage 2. The numbers are medians in
packets per second:

| Load | Two workers | Stage 2 |
| --- | --- | --- |
| Receive, 64 bytes | 12,993 | 105,124 |
| Receive, 1472 bytes | 19,206 | 79,225 |
| Send, 64 bytes | 12,204 | 31,011 |

A caller waited for the registry lock in 4,312,823 of 4,526,283 takes with two
workers, and in 0 of 21,518,234 with stage 2. There was no run on a Pi 4.

**Q7. Should the port entry of the bridge merge with the entry of the
registry?**
Both describe the same 16 ports, and a merge would remove perhaps 200 more
lines. The host tests of the stack would then need a registry. Recommendation:
no.

## 7. Stages

One agent builds each stage, and it is reviewed before the next one starts.
Every stage leaves a tree that boots.

Every stage must pass the boot gate: `ping_boot.py`, `dhcp_boot.py` and
`udp_boot.py` on AMD64 and generic AArch64 with `--nic virtio`, `e1000e` and
`usb-net`, the RPi4b boot, and the two AMD64 acceptance images with
[run_qemu.py](../../../testing/netadapter/run_qemu.py) (without and with
`--virtio`). No log may hold a quarantine, a session that ended or a bridge
fault. No QEMU machine runs genet or rp1-gem with a link, so these two need a
board run after stages 2 and 7.

### Stage 1: one wait

- The registry has no job. `__WorkerMain` becomes two functions, one that calls
  `__ServicePorts` and one that calls `__NextDeadline`. `worker.c` calls the
  first before each pass and uses the second for its wait (N1).
- The lock, the hooks and the whole bridge stay. The hooks still signal the wake
  event, now to their own thread, which costs an empty pass.
- A build with a suite starts the runtime without the hooks (N9). The suites
  still call the registry from their thread, under the lock.
- Files: `registry.c`, `registry.h`, `registry-private.h`, all of `runtime/` but
  `protocols.c` and `random.c`, `main.c`.
- Host tests: `registry_test.py --mutation-check`, `stack_adapter_test.py`
  without and with `--tsan`. New cases: the wait ends at the earlier of two
  deadlines, a client descriptor ends it, a failed attach leaves nothing in the
  set.
- Boots: the latency line is compared with a boot of the old tree.
- Can be deleted: `__WaitForWork`. The way back is to restore the job.

As built on 2026-12-23:

- `NetworkAdapterRegistryServicePorts` and `NetworkAdapterRegistryNextDeadline`
  replace `__WorkerMain`. The second one gives nanoseconds, like the clock of the
  stack. `__EarlierDeadline` in `worker.c` takes the earlier of the two deadlines.
- The runtime calls `NetworkAdapterRegistryInitialize` and gives it the event set
  and the wake event. Both stay open after a stop, because the ports keep their
  clients in the set. A later start uses them again.
- `NetworkRuntimeConnectAdapters` installs the hooks. `main.c` leaves it out in a
  build with a suite. `AF_INET` sockets are no longer refused there.
- A deadline that has passed no longer skips the wait call. The call returns at
  once and collects the wake event, which saves an empty round.
- The rule for a clock that cannot be read moved from `__WaitForWork` to the wait
  of the stack worker: a wait without an end, and no spinning.
- The 1000 ms limit is gone already. Every round services the ports, and a round
  comes at least every 100 ms. Stage 2 must bring its own safety net.
- Nobody services the ports after a stop of the runtime. N14 closes that in stage
  8.

### Stage 2: work source and end of pass

- N2, N3, N4 and N5. `NetAdapterTransportPoll` is split into reading one message
  and sending requests. `backend.c` becomes `adapters.c`.
- `TxSubmit`, `TxCancel` and `RxRelease` mark the port. They still wake the
  worker, because a suite may call them from its own thread.
- Files: `transport.c`, `registry.c`, `registry-calls.c`, `core.h`, `pass.c`,
  `runtime/`, `CMakeLists.txt`.
- Host tests: two busy ports get the same number of turns. A port with endless
  messages does not delay a due timer or another source. The gate closes at 90
  waiting frames (built: 89) and opens again. Frames of one pass leave in one batch, with an
  acknowledgment made in `OnPassEnd`. A port with 17 requests sends the last one
  in the next pass without a sleep.
- Boots: also the board run of Q6.
- Can be deleted: the loop over messages in `NetAdapterTransportPoll`.

As built on 2026-12-24:

- `NetworkAdapterRegistryServicePorts` is gone. `NetworkAdapterRegistryHasMessage`
  and `NetworkAdapterRegistryRunMessage` are behind the work source, and
  `NetworkAdapterRegistryEndPass` runs after each pass. The source itself is in
  `runtime/adapters.c` and has a quota of 16 (`NET_ADAPTER_MESSAGE_QUOTA`).
- `HasMessage` keeps the port it found for `RunMessage`, so the clients are asked
  once per item. It takes no lock. The worker alone creates and destroys sessions.
- A visit stores the next deadline of its port. The end of a pass therefore looks at
  the ports without the lock and takes it once for each port that it visits.
  `NetworkAdapterRegistryNextDeadline` takes no lock and no argument.
- Everything that changes a session marks the port, not only the packet calls:
  a message, `Discover`, `Remove`, `Close` and `Snapshot` too. The mark
  is cleared at the end of the visit, so a visit does not ask for another one.
- The visit once per second is part of `__EntryDeadline`.
- A message is read without a clock reading and is not in the hold time of the lock
  statistics. The pass measures it.
- The reply to a control request goes to the session right after the message that
  brought it. Before, the events of a poll came first.
- The gate asks the bridge with `NetBridgeRxHasRoom`. It counts free places in the list
  and no free records, as section 3.4 says. It asks for 40 places and not for the 39 of
  N5 (`__MESSAGE_ROOM` in `runtime/adapters.c`). The frame that the stack took last is
  out of the list, but its record comes back one round later, after the next message
  was read. With 39, an endless flood of full messages lost one frame of nearly every
  message. With 40 the gate closes at 89 waiting frames, and no frame is refused.
- The hooks and the packet calls still signal the wake event on their own thread. That
  costs one empty pass after each round with traffic, until stages 4 and 6.

### Stage 3: a send never waits

- N6 and N7. This stage can be built first or at any point before stage 5. Q1
  is answered, and N7 is built (2026-12-23): the kernel and the link part are in
  the tree, and the port link already has the no-wait mode. What is left for
  this stage is N6, the request that could not be sent.
- **Decided on 2026-12-26: N6 is not built.** The session already repeats a
  request after 1000 ms, three times, so a kept request in the port would be a
  second record of the same request. A send can only fail for a full ring, and
  a busy port puts 2724 bytes into the 16 KiB ring of its driver (16 records,
  a window of 4). In a host probe one or two busy ports never filled it. Three
  ports of one driver process filled it after the driver stood still for 2
  seconds. Every failed send in the recorded boot logs went to a driver that
  had ended, where a kept request repairs nothing. What stays as it is: after a
  failed send the same request goes out 1000 ms later, a newer batch can pass
  it, and the driver refuses that batch. Only the log changes: one warning when
  the sends of a port start to fail, and one line when they work again. If the
  behaviour is wanted later, it belongs in the request scheduler of the
  session, which already holds the request, its deadline and its attempts.
- As built on 2026-12-26: the entry of a port has a send state, `WORKING` or
  `FAILING`, and a count of failed sends (`__UpdateSendState` in `transport.c`). The
  warning names the request that failed first. The line for sends that work again is a
  debug line, like the other good news of a port. A new session starts in `WORKING`,
  and a session that ends while its sends fail gets no second line. A ring that is
  nearly full can still take a small request between two batches, which gives a pair
  of lines each time. In the probe eight ports logged 10 warnings for 90 failed sends.
- Files with way a: `kernel/ipc.c`, the Gracht link for Vali (`shared.c`,
  `client.c`, `vali.h`), `client.c` and `transport.c` of the registry.
- Host tests: `ipc_boundary_test.py` and `ipc_send_length_test.py`, both with
  `--mutation-check`, get a passed deadline on a full ring with and without an
  async context. The registry tests get a send that fails: the same request goes
  out later, no new request passes it, a close replaces it, and it is dropped
  after 1000 ms.
- Boots: also the kernel boots of AGENTS.md. Nothing can be deleted.

### Stage 4: every call on the worker

- N8 and N10. Discovery and removal become commands. The suites get the test
  header. `SetHooks` moves before the start of the worker in production.
- Files: `main.c`, `runtime.c`, `runtime.h`, the three suites,
  `registry_send.h`, the new test header, `hardware_test.c`.
- Host tests: a discovery and a removal in quick order end in the right state, a
  full queue is logged, a call after the stop is refused and its record is
  freed.
- Boots: the acceptance images matter most here.
- Can be deleted: the wake calls in `registry-calls.c`.

As built on 2026-12-26:

- `NetworkRuntimeCallWorker(function, context)` submits a `NET_COMMAND_CALL`. It is a
  use of the command queue of the stack, which the interface query already used
  ([interfaces.c](../runtime/interfaces.c)). Section 3.7 calls this the first
  production use, which was no longer true.
- A device event costs one allocation of 8 bytes, one cell of the queue (232 bytes,
  allocated once) and one wake event. Nothing is added per packet.
- `NetworkRuntimeConnectAdapters` is a step inside `NetworkRuntimeStart` now. The
  hooks have to go in after the stack exists and before the worker starts, and both
  happen in there. The argument `connectAdapters` leaves the step out in a build with
  a suite (N9). A start that fails after it removes the hooks before it frees the
  stack.
- The first start finds no port, so nothing is replayed. A later start, which only the
  host tests make, replays the ports on the starting thread. The first pass takes the
  reports.
- The hooks of a removal run inside the command, on the worker.
- The test header is `testing/netadapter/registry_worker.h`. A wrapper
  `NetTestRegistryX` stands for `NetworkAdapterRegistryX`. A call waits for 10
  seconds at most. Its record is on the heap, so a worker that comes too late never
  writes to the stack of a caller that gave up.
- `hardware_test.c` needed no change. It calls none of the wrappers, and the linker
  drops them.
- The wake calls of `registry-calls.c` are gone. `Discover`, `Remove` and `TestAttach`
  in `registry.c` still wake the worker, which costs an empty round for each device
  event. They go in stage 5 with `NetworkAdapterRegistryWakeWorker` and the wake
  argument of `NetworkAdapterRegistryInitialize`.
- A joined host test checks at the registry lock that every public call comes from the
  worker while it runs.

### Stage 5: the lock goes

- R2. `registry-lock.c` is deleted, and its clock function moves to
  `registry.c`. The latency report of `worker.c` shows the longest end of a pass
  in place of the lock numbers.
- Files: all of `adapters/registry`, `worker.c`, `CMakeLists.txt`.
- Host tests: `registry_test.c` and `stack_adapter_test.c` lose their mutex.
  They check that every registry call comes from the thread of the worker. A
  mutation that adds a call from another thread must be caught.

As built on 2026-12-27:

- `registry-lock.c`, the lock statistics and `NetworkAdapterRegistryGetLockStats` are
  gone. The clock function is a static function of `registry.c`. The `Locked` ending
  went too. The discovery of one port is `__DiscoverPort` in `registry.c`, and the
  removal is all in `NetworkAdapterRegistryRemove`.
- The mask of changed ports is a plain number. Nothing in the registry is atomic.
- `NetworkAdapterRegistryWakeWorker`, `g_wake` and the wake argument of
  `NetworkAdapterRegistryInitialize` are gone. A device event is a command, and its
  submit wakes the worker. The end of the same pass visits the marked port.
- `NetworkAdapterRegistryEndPass` returns the time from its start to the end of the
  last visit. It reads the clock once, where each visit read it before, and not at all
  without a visit. The worker keeps the longest time for the latency report. That time
  can also cause a report, as the wait for the lock could.
- netd does not check the rule "only the worker calls the registry" at run time. The
  joined host test does, in `stack_adapter_test.c`. Its runner makes a wrapper for
  every function of `registry.h`. The wrapper looks at the thread and refuses a call
  from inside a hook. With `--tsan --mutation-check` the wrapper does not look at the
  thread, and ThreadSanitizer must report a data race for a device event that is
  handled on the server loop.
- The test itself no longer steps the driver model on its own thread. It hands the
  step to the worker, which runs it inside its wait.
- `TestStopWaitsForHookInsideBridge` had no case left. The worker runs the hook and the
  shutdown, so a stop cannot begin its work while a hook is inside the bridge.
  `TestStopReturnsAFrameThatJustArrived` holds the hook until the stop was asked for,
  and checks that the buffer of the frame goes back first. The receive gate stays
  until stage 6, and `stack_shutdown_test.c` covers it, now with a mutation.
- The boot gate passed on 2026-12-28 on the tree of 26 December with this netd, on a
  busy host. The driver-end boot with virtio failed there on one error line of the
  kernel (`ScDmaAttachmentCompleteStop`, a busy DMA stop). It passed with the newer
  versions of three kernel and deviced files, which log that case as normal. On QEMU
  the longest end of a pass was 5 to 354 ms. Under the same load the old netd held the
  lock for just as long (79 to 152 ms, against 31 to 206 ms for the end of a pass, in
  three boots each). No board run has shown the new number yet.

### Stage 6: receive and port entries

- N11 for the five lists of this side, N13, R4, R6, R8.
- Files: `bridge.c`, `ports.c`, `rx.c`, both headers of the bridge,
  `lifecycle.c`, `core-private.h` (`RemovalSeen`).
- Host tests: `bridge_test`, `stack_lifecycle_test` and every test that links
  the bridge. New mutations: a frame of an old instance is taken, a port entry
  is freed while a buffer is out, a removal followed by a rediscovery loses the
  removal.
- Can be deleted: `lifecycle_thread_test.c`, most of `bridge_thread_test.c`.

As built on 2026-12-28:

- The event of a port entry (`NetBridgeLifecycleEvent_t`) has the flag `RemovalWaits` in
  place of the two revisions. The stack clears it with `NetBridgeFinishRemoval` after it
  has removed the interface.
- Without a revision, `NetBridgeReleasePort` compares the event with the port entry: the
  instance and the state must be the same, and the entry must not be in the lifecycle
  list. A release that waits is one state in the entry (`Release`). It needs no copy of
  the event, since every report clears it.
- `PublishedInstance` went, as it always had the value of `InstanceId`.
- The receive offer and the port report wake nobody (R7). A pass sees their work by
  itself, but a visit of a port can report a state after the pass, when the worker has
  already decided to sleep. The lifecycle source therefore has a deadline: it is due at
  once while its list holds an entry. The wait asks for the deadlines after the visits.
  Without this, the attach of a driver was only seen after the recovery wait of 100 ms.
  The result source needs the same in stage 7, when the wake of the `Transmitted` hook
  goes.
- `NetBridgeWakeWorker`, `Wake` and `WakeFailures` stay for that hook. Its counters and
  `WakeFailures` are still atomics. All others are plain, and `NetBridgeGetStats` is only
  called on the worker.
- An index list has no count, so `NetBridgeRxHasRoom` walked the waiting frames in this
  stage. Since stage 7 (2026-12-28) the plain counter `RxWaiting` holds their number.
- The bridge is idle when every receive record is free. The states of the records say so.
- The receive records still have to be a power of two, although no ring needs it now.
- `bridge_thread_test.c` only has the transmit side left. The mutation "a stop ignores a
  receive hook that is inside the bridge" went with the gate, since the worker runs the
  hook and the stop. "A stopped bridge takes received frames" took its place.
- `stack_adapter_test.c` checks at every sleep of the worker that no report and no frame
  waits.
- The boot gate ran on 2026-12-28 on the tree of 26 December with this netd, and passed
  but for one boot. `driver_end_boot.py --nic usb-net` fails on that tree, with the netd
  of stage 5 in the same way, because its deviced and usbd do not know the event
  `driver_ended` yet. It passed with this netd on a tree that has them. The longest end of
  a pass was 3 to 167 ms on QEMU. No board run has been made.

### Stage 7: transmit

- N12 and R5, in `tx.c`, `tx-results.c` and both headers of the bridge.
- Host tests: `bridge_test`, `output_test`, `tcp_test`, `udp_test`. New
  mutations: a result with an old generation is taken, a result of another
  instance is taken, a second result is delivered.
- Boots: also the board run for genet and rp1-gem.
- Can be deleted: the rest of `bridge_thread_test.c`.

As built on 2026-12-28:

- A transmit record is a plain structure with `Generation` and one state. The hook takes
  a result only in the state `SUBMITTED` and sets `RESULT_READY`. The record stays in
  that state until its completion function has returned, so a frame that the completion
  begins gets another record.
- No path of `NetworkAdapterRegistryTxSubmit` calls back into the stack. It looks up the
  session and the slot, fills the checksum if the driver cannot, and marks the slot as
  queued. So a failed submit just gives the slot back.
- A result for a record that is not with the adapter is stale. It does not fault the
  bridge. A second result before the first was delivered is counted in
  `TxHooksDuplicate`. `TxHooksUnexpected` went with the fault that it counted.
- A stop of a port and `NetAdapterDriverEnded` report cancelled frames after the pass.
  The result source is due at once while its list holds a result, as the lifecycle source
  is. In the registry of today a state report always comes with these results and keeps
  the worker awake too, so the joined test holds that report back to see the rule.
- `RxWaiting` is new in `NetBridge_t`. An offer raises it, `NetBridgeRxNext` lowers it,
  and `NetBridgeRxHasRoom` reads it.
- With the wake went the empty round that every transmit result cost, and
  `NetBridgeConfig_t` has no `Wake` any more. `NetCoreConfig_t.Wake` stays for commands
  and sockets.
- The bridge does no atomic step for a frame but two loads of its state. Before, a
  frame took four compare and exchange steps, seven atomic stores and a wake.
- The transmit records still have to be a power of two, although no ring needs it now.
- `bridge_thread_test.c` is gone. `core_test.py` has 20 mutations for the results.
- The boot gate passed on 2026-12-28, 34 boots with no second try: 33 on the tree of 26
  December with this netd, and `driver_end_boot.py --nic usb-net` on the tree that has the
  event `driver_ended`. The longest end of a pass was 3 to 74 ms on QEMU. No board run
  has been made, so genet and rp1-gem have not sent a frame with this netd.

### Stage 8: clean up

- `ring.c`, `ring.h` and `ring_test.c` go. The documents that describe the two
  workers are brought in line, `threading.md` first.
- The answer to Q4 is built: N14, or the removal of the shutdown.

As built on 2026-12-28:

- `ring.c`, `ring.h` and `ring_test.c` are gone. Nothing outside netd used them.
- The numbers of receive and transmit records can be any numbers now. The bridge still
  refuses a configuration without records. A test runs a bridge with 6 and 12.
- The close of the ports (N14) has no loop of its own. The runtime has one more state,
  `CLOSING`, and the worker goes on with its rounds in it. The passes of
  `NetCoreShutdown` read the answers, the end of the pass sends the requests, and the
  wait is the same one.
- The registry has one new function that changes nothing,
  `NetworkAdapterRegistryNextOpenPort`. The worker uses it to find the ports to close, to
  see if it is done, and to name the ports in its warning.
- Two kinds of ports without an open session are closed as well. A driver that waits to
  attach would get a session at the end of the next pass. A quarantined port 0 would add
  the other ports of its device again after they were closed. Neither driver gets a
  request.
- The close has a limit of 4 seconds of its own. The 5 seconds of `NetworkRuntimeStop`
  are counted by the calling thread and include the time until the stack is idle, so they
  cannot make the worker leave.
- The case of a faulted bridge is unchanged from before this stage. While the bridge holds
  records, the worker stays, `NetworkRuntimeStop` returns `OS_EBUSY` and logs the fault,
  and the ports stay open. They need no close, because the worker still serves them. A
  late result can still make the stack idle, and the next stop then finishes. A faulted
  bridge that holds nothing takes the normal path.
- The worker clears the hooks, so the thread that stops the runtime makes no call of the
  registry at all.
- A stop used to leave the port of the joined test open, and all its runs used one
  session. The test announces the driver again for each run now.
- The boot gate ran on 2026-12-28 on the same two trees as stage 7, with this netd. Of
  34 boots 33 passed at the first try. `ping_boot.py --nic usb-net --usb-replug` on
  AMD64 passed its network checks, but failed on two kernel lines about a wake of
  `xhci.dll` (`SchedulerQueueObject`, `__WakeSequence`). It passed when it was repeated.
  The kernel of that tree is older than the change to the futex wake of 27 December. The
  fault case of the stop was put back after that, and 13 boots with the final netd
  passed at the first try, that one twice among them. No boot stops the runtime, so only
  the host tests have run the close of the ports. No board run has been made.

## 8. Tests

| Test | What happens to it |
| --- | --- |
| `bridge_thread_test.c` (477 lines) | Goes. It lets a hook thread and a worker thread meet, and there is only one. |
| `lifecycle_thread_test.c` (196) | Goes. It tests the repeated read of a port entry. |
| `ring_test.c` (136) | Goes with the ring. |
| `bridge_test.c`: `TestWakeFailure`, `TestResultBeforeSubmitReturns`, `TestResultBeforeFailedSubmitFaults` | Go with the wake and the two faults. |
| `stack_shutdown_test.c`: `TestPausedReceiver` | Goes with the receive gate. The tests of the submit gate stay. |
| `stack_adapter_test.c`: `TestLockWaitIsMeasured`, `TestWorkerLocksOnePortAtATime`, `TestStopWaitsForHookInsideBridge` | Go. |
| `registry_test.c` | Loses `TestScanWaitIsNotCounted`, `TestWaitEndsAtTheDeadline` and `TestCallsWakeTheWorker` in this form. Their mutations move to the new wait. |
| Reattach, quarantine, replacement and log tests of the registry | Stay as they are, with their mutations. |

ThreadSanitizer still covers the command queue, the submit gate and the
Internet sockets. `stack_adapter_test.py --tsan` shows any
registry access from a wrong thread once the lock is gone.

New tests:

- A joined test in `stack_adapter_test.c` that runs the real loop with the
  driver model behind mock client descriptors, instead of stepping the model
  under a lock. It covers receive, transmit, replacement, removal and stop.
- A check that no hook enters a session. The test backend sets a mark while the
  driver model is inside a session function, and every backend call checks it. A
  mutation that dispatches a frame from the hook must be caught.
- A flood test: one port delivers without end while a second port, a timer and a
  command must all make progress within a fixed number of passes.

`core_test.py --mutation-check` has no mutation for a bridge file today. Stages
6 and 7 add the first ones. The mutations of the session core (`packet_test.py
--mutation-check`) do not change.

## 9. Risks

- **A hook calls into a session.** The lock made this mistake show itself as a
  hang. Without it the session would be changed in the middle of a step, and
  nothing would stop. The plain lists prevent it by design, and the test above
  guards the rule. The header of `registry.h` must state it clearly.
- **A blocked send.** Solved on 2026-12-23, see Q1: a send to a driver never
  waits.
- **The other direction.** The drivers do not wait in a send either. The link of
  a driver keeps an event that finds no room and sends it later (since
  2026-12-23). A full ring still delays the events, so netd must read often
  enough that its 16 KiB client ring does not fill. An event with one record
  takes about 140 bytes, so the ring holds about 116 of them. A port can have
  127 receive buffers with the driver. If frames come one per event while
  another port holds the gate closed, the ring can fill. Today the registry
  worker empties it faster. The flood test must cover two ports, and the drivers
  that group their completions make it unlikely.
- **Long items.** Attaching a port, a full message of 39 records and
  `NetAdapterDriverEnded` with many frames in flight all run inside one item or
  one step. A timer waits for them. The latency report shows it.
- **A forgotten mark.** A call that changes a session and does not mark its port
  leaves work undone until the visit of section 3.5, up to one second later.
- **The acceptance suites.** They change in stages 1 and 4. A mistake there
  would hide a broken driver. Both images must be shown to fail when a frame is
  damaged on purpose, once per stage.
- **TCP work in another session.** No stage edits a file in `stack/api/inet` or
  `stack/protocols/tcp`. Both see the same `NetModuleServices_t`, the same
  `WakeWorker` and the same `OnPassEnd`. Shared files are `core_test.py` (small
  insertions) and the statistics of the bridge. `tcp_test.c` and `inet_test.c`
  link the bridge and must be run in stages 2, 6 and 7. What changes for TCP is
  time: its frames leave at the end of the pass.
- **Other changes in the same files.** `registry.c`, `session.c` and `main.c`
  were edited while this was written. Stage 1 starts after that work is
  accepted.
