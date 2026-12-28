# Recovery and lifecycle

[Documentation index](README.md)

## Request scheduling and retry

[request-scheduler.c](../adapters/session/request-scheduler.c) returns at most one
request per `NetAdapterNextRequest` call. The transport invokes it repeatedly
within its work budget. The scheduler handles pending control deadlines, gives
close priority, applies stop intent, retries overdue batches, sends ACK/drain
work, advances lifecycle/query work and finally publishes new running RX/TX
batches.

Only one control transaction is pending at a time. Batch submissions have their
own window, and ACK/drain work has separate state and timers. A pending link or
counter query therefore does not block all packet and recovery traffic.

| Missing result | Recovery |
| --- | --- |
| Control reply | Resend the same logical operation; use a fresh Gracht message ID. |
| Batch admission | Resend the lowest overdue unresolved batch with the same ID and descriptors. ACK fields may advance. |
| ACK confirmation | Resend cumulative cursors until driver progress confirms retirement. |
| Completion chunk or drain end | Start a new drain attempt with a new request ID and the current contiguous completion cursor. |

The default limit is three sends at one-second retry intervals. A send error is
uncertain delivery, not an admission rejection. A late reply must still match
the pending control serial, or the packet/session identities used by events.
An empty nonblocking inbox (`ENODATA`) is normal; it is not driver disconnection.

## Recover missing completions

Normal completions are pushed by the driver. `drain` is the recovery path, not a
required round trip for each packet. Progress reporting can expose a missing
sequence. Periodic drains while packets are outstanding also recover a lost final
event when no later event exists to expose the gap. The interval is 100 ms while
the driver holds TX packets, because a lost TX completion holds a TX slot. It
counts from the first TX packet, so a frame that completes in time costs no
drain. With only RX buffers at the driver, which is the normal state of a port
without traffic, the interval is 2000 ms. A last RX completion that was lost can
therefore reach the consumer up to two seconds late.

A drain remembers why it was started (`enum AdapterDrainReason`). If completions
were missing, or the drain had to be sent again, other events may be lost too.
The end of such a drain asks for the link with `get_link`. The end of a periodic
poll does not. See [Link changes](flows.md#link-changes).

1. Send `drain(session, new request_id, ProcessedCompletion, limit, ack)`.
2. The driver sends a bounded snapshot of completion records, plus `drain_end`.
3. Merge live and recovered records by completion sequence. Deliver each packet
   at most once; never advance the processed prefix over a missing sequence.
4. Validate the end marker and wait until all records through its end have been
   processed. The end event can arrive before the chunks and is insufficient by
   itself.
5. Publish the resulting ACK prefix. Only confirmed progress restores the
   corresponding driver record capacity.

If an attempt times out, the next attempt uses a new drain ID and starts after
the current processed prefix. Repeated failures eventually request safe close.
Source: [request-scheduler.c](../adapters/session/request-scheduler.c),
[events.c](../adapters/session/events.c), [buffers.c](../adapters/session/buffers.c).

## Stop and restart

`NetworkAdapterRegistrySetRunning(device, port, false)` records stop intent. TX
admission from callers stops immediately; the worker then moves eligible run
states into `STOPPING`.

1. Cancel locally queued TX with `OS_ECANCELLED`. Leave already prepared batches
   intact because the driver may be using their slots.
2. Stop creating new batches and resolve every published batch to a consumed
   admission result. If this cannot be achieved, use close recovery.
3. Send `stop_run` with the current run ID and final admitted batch cursor.
4. A successful reply supplies the run's final completion sequence. Drain and
   process through that barrier, obtain confirmed completion ACKs through it,
   and wait for all admitted batches to be retired.
5. Enter `STOPPED` only when these conditions hold and no TX/RX descriptors remain
   outstanding with the driver.

Stopped sessions keep their registered pools. Link/counter queries remain
available. `NetworkAdapterRegistrySetRunning(..., true)` restarts only from
`STOPPED`: increment the run ID, prepare the next run, prime RX and start again.
Batch and completion sequences remain session-wide and do not reset.

A caller can still hold an RX token or a TX packet being built during stop.
An old TX build token cannot be submitted in the next run; cancel it explicitly.
These local tokens do not grant the driver access to the slot.

## Close and release memory

Close is stronger than stop. `NetworkAdapterRegistryClose` moves the registry
entry to `CLOSING` (see [Registry entry states](#registry-entry-states)) and
requests a close. Once a session ID is known, the core can abandon a pending
non-close control request and issue close without completing the normal stop
sequence. If open is still unresolved, its outcome must first be recovered.

```mermaid
flowchart TD
    C[Close requested with known session] --> RPC[Send close for exact session]
    RPC -->|Successful reply| CLOSED[CLOSED: driver no longer uses pools]
    RPC -->|Failed or exhausted close| Q[QUARANTINED: keep session and storage]
    CLOSED --> TOKENS{Any local packet tokens left?}
    TOKENS -->|Yes| WAIT[Wait for RX release or TX cancel]
    WAIT --> TOKENS
    TOKENS -->|No| FREE[Free buffers, adapter and client for removed entry]
    Q -->|Device removed after its driver ended| CLOSED
```

A successful close is the driver's guarantee that it no longer accesses any
pool memory. `NetBuffersClosed` marks both pools retired and converts unresolved
driver work into cancelled results. Worker-managed leases are released, with TX
cancellation callbacks where needed. Consumer-held RX packets and TX build
tokens remain valid until explicitly released or cancelled.

The end of the driver, or the removal of the device, proves the same once the DMA
of the device has stopped.
`NetAdapterDriverEnded` then does the same steps without a message to the driver,
from any state. Only `NetworkAdapterRegistryRemove` calls it, see
[When the driver of a port ends](#when-the-driver-of-a-port-ends).

`NetAdapterDestroy` returns `OS_EBUSY` while local packets still need storage.
The registry keeps the entry, allowing release/cancel by device and port even
after removal. Returning the last token marks the port for cleanup.

When the runtime stops, the stack worker closes every port in this way once the stack is
idle, before it leaves. It serves the ports until each session has ended or is quarantined, for 4
seconds at most (see [Stopping](threading.md#stopping)). A port that was closed stays
`CLOSED` in a later run until its driver is announced again. A stack that does not become
idle, for example because its bridge is faulted, keeps the worker and the open ports.

## Failure and quarantine

| Condition | Result |
| --- | --- |
| Failure before a session exists | `FAILED`; no pool registration needs to be undone. |
| Ordinary failure after a session exists | Record `LastError`, request close and move to `CLOSING`. |
| Open retry exhausted or successful open has no usable session identity | `QUARANTINED`; the driver may have opened a session. |
| Close fails or its retries are exhausted | `QUARANTINED`; storage cannot safely be freed. |
| Packet admission rejection | Finish that descriptor locally; do not infer rejection of unrelated packets. |
| Duplicate completion | Ignore repeated delivery without issuing another consumer callback. |

RX admission rejection also delays replacement posting by the retry interval.
Consecutive RX batches with every descriptor rejected count toward the retry
limit; reaching it fails the session with `OS_EBUFFER`. A batch with an accepted
RX descriptor resets that failure count.

A session that ends in `FAILED` or `CLOSED` without being asked to is replaced,
see [Reattach after a failed session](#reattach-after-a-failed-session).

Quarantine stops normal request generation. A fault event, a newer generation or
a timeout is not evidence that the old DMA access ended. The registry does not
free quarantined entries or attach replacements over them. A driver that is
still running but answered too late keeps its port in quarantine.

### When the driver of a port ends

One event ends a quarantine: `device_update` with `connected` false from deviced.
deviced sends it when the process of the driver has ended or the device was removed,
and the DMA of the device has stopped ([device.gr](../../../protocols/device.gr)).
`NetworkAdapterRegistryRemove` then closes the session of every port of the
device, whatever state it is in, frees the shared memory and removes the ports.
The event normally arrives before the retries of a session are used up, so most
sessions never reach quarantine.

deviced only sends the event when it can prove that DMA has stopped, and that
depends on the bus:

| Adapter | After a crash with DMA open |
| --- | --- |
| PCI function (Virtio, Intel e1000e) | The event is sent. |
| Ethernet block of the Raspberry Pi 4 (genet) | No event. deviced cannot stop DMA on the platform bus. |
| Ethernet block of the Raspberry Pi 5 and the CM5 (rp1-gem) | No event. deviced cannot stop DMA for one child of the RP1. |
| USB adapter (usb-cdc) on xHCI | The event is sent a little later. deviced tells usbd, usbd ends the transfers of the ended driver and removes the device, and the removal sends the event ([removable-devices-design.md](../../../docs/removable-devices-design.md), stage V6). When the USB controller driver cannot prove that it let go, no event is sent. |

Without the event the port stays in quarantine with its memory until netd ends.

A pulled USB adapter gives the event. usbd removes its device in deviced, and the
USB controller driver has proven by then that it let go of the pools. deviced asks
the driver of the adapter first, which frees it. A pull logs no fault and no reattach.
When the USB controller driver could not prove it, no event comes
([removable-devices-design.md](../../../docs/removable-devices-design.md)). The port
then ends in one of two ways:

- The session is still open when the driver lets the adapter go. The driver sends a
  fault, answers the close of netd with `OS_ENOENT`, and the port stays in quarantine
  like the ones above.
- The session was closed before that, for example after an earlier fault. The driver
  answers the first request of the next session with `OS_ENOENT`, and the registry
  removes the port, see
  [When the driver has no such device](#when-the-driver-has-no-such-device).

deviced never starts an ended driver again, so a removed port does not come back
today. If a driver served the device later, it would be announced with
`protocol_device` and get a new port and a new interface.

## Reattach after a failed session

A driver that reports a fault keeps the session open and refuses new packets
until its client closes it. The registry therefore closes the session and opens
a new one with the same driver. A session that the core fails (a timeout, a
broken rule, a refused request) is handled the same way. `__ReattachFailedSession`
in [registry.c](../adapters/registry/registry.c) does this for an `ATTACHED`
entry whose session has reached `CLOSED` or `FAILED`:

1. The driver of the entry becomes its `PendingDriver`, and the entry goes to
   `CLOSING`. From here on it takes the path of a replaced driver.
2. `__FinishClose` destroys the session and its Gracht client. Packets that a
   consumer still holds delay this step.
3. The entry waits in `WAITING_FOR_DRIVER` until `AttachAfter`. Then
   `__AttachPendingPort` opens a session with a new instance.

The wait is one second after the first failure and doubles with each further
one, up to 30 seconds. It counts from the moment the worker sees the failure.
A session that has been `RUNNING` for 60 seconds without a break sets the wait
back to one second. The numbers are the `NET_ADAPTER_REATTACH_*` values in
[registry-private.h](../adapters/registry/registry-private.h).

Another driver that is announced for the port in this time takes over. It does
not wait. The same driver announced again changes nothing.
`NetworkAdapterRegistryClose` ends the wait, and the port stays closed. A
`QUARANTINED` session is never replaced like this, because the driver may still
use its memory. A removed port is not reattached.

The hooks report what they report for a driver replacement: the last states of
the old instance, then `INFO` of the new one. `Removed` is not called, so the
stack keeps the addresses and routes of the interface.

### When the driver has no such device

A driver answers `get_info` with `OS_ENOENT` when it does not know the device. This
happens when the device was removed and deviced could not send `device_update`. Another
session would get the same answer, so `__UpdatePort` removes the port on the first one.
The port takes the path of a removed device: `Removed` is reported, the log line says
`its driver has no such device`, the slot is free, and nothing is reattached. If the
device is announced again with `protocol_device`, it gets a new port.

No proof that DMA has stopped is needed. `get_info` is the first request of a session.
The pools are only created after the reply to `open`, so at this point the session has
shared no memory with the driver.

The rule only covers this answer to this request. These cases keep the delays above:

- another error in the answer to `get_info`, or an answer that cannot be read
- a `get_info` that could not be sent or got no answer
- `OS_ENOENT` in the answer to a later request
- a port above 0 that port 0 lists in its `port_count`, because port 0 would add it
  again at once

## Removal and driver replacement

The `device_update` event of deviced calls `NetworkAdapterRegistryRemove`, which
clears pending drivers and closes the session of every port of that device. The
hooks of a port run in this order, on the stack worker, inside the command of the
event: `Removed`, `Transmitted` with `OS_ECANCELLED` for each frame without a result,
and `State` with `CLOSED`. The worker destroys the session on its next pass. Received
packets that the stack still holds and TX packets it is building delay that. The return
of the last one marks the port, and the end of that pass visits it.

If discovery reports a new driver for an existing port, the registry records it
as `PendingDriver` and closes the old adapter. It attaches the new driver only
after the old adapter and client have been safely destroyed. Extra ports from the
old driver are also closed; the new port-zero capability reply determines the new
port count. Held local packets or quarantine can therefore delay replacement.

The Removed hook distinguishes physical removal from a driver close. The stack
removes the logical interface, addresses and routes on physical removal. A driver
replacement preserves them for ports the replacement still exposes. The bridge
keeps a flag that a removal waits. Later state updates do not clear it, so an immediate
rediscovery cannot inherit the old device's configuration. A removal that failed is
tried again with the next report of the port. The bridge reuses a port entry when its
instance is gone, the interface is removed and all received buffers have returned. A
new report ends an earlier release request.

### Registry entry states

Each registry slot has one `enum AdapterEntryState` in
[registry-private.h](../adapters/registry/registry-private.h). `Adapter` is set only in the three states
with a session.

| State | Meaning | Next |
| --- | --- | --- |
| `FREE` | The slot describes no port. | `WAITING_FOR_DRIVER` when a port is discovered. |
| `WAITING_FOR_DRIVER` | A driver was announced, or the session of the driver failed. It attaches on a worker pass, after the delay if there is one. The entry still has the instance of the closed session, which no packet call accepts. | `ATTACHED` on attach. `CLOSED` or `FREE` on close, `FREE` on removal. |
| `ATTACHED` | The session is in use. | `CLOSING` on close, on driver change or when the session failed, `REMOVING` on removal or when the driver has no such device. |
| `CLOSING` | The session closes and the port stays. | Once destroyed: `WAITING_FOR_DRIVER` if a driver waits, else `CLOSED`. `REMOVING` on removal. |
| `REMOVING` | The port is gone, `Removed` was reported, and the session closes. | Once destroyed: `WAITING_FOR_DRIVER` if a driver was announced since, else `FREE`. The instance is dropped. |
| `CLOSED` | No session and no driver. Only the device, port and instance are kept, so a later removal can still report the port. | `WAITING_FOR_DRIVER` when a driver is announced, `FREE` on removal. |

The functions that change the state are in [registry.c](../adapters/registry/registry.c):
`NetworkAdapterRegistryClosePort` and `__RemovePort` build on
`__CloseSession`, and `__FinishClose` destroys a closed session and picks the
next state.

## Inspect progress

`NetworkAdapterRegistrySnapshot` returns cached state immediately and requests
fresh driver counters for a later snapshot. It does not synchronously refresh
them. A discovered entry still waiting for local attachment reports `INFO` with
the remaining snapshot fields zeroed.

Useful distinctions when investigating a stalled port:

- `RUNNING` with link down: new TX is rejected even though run setup succeeded.
- Free TX slots with no new batches: inspect outstanding/completion limits and
  unretired batch count, not just free slot count.
- Increasing processed completions with unchanged acknowledged progress:
  retirement confirmation is missing; local ACK publication alone is insufficient.
- `the worker leaves while the drivers of these ports have not closed`: the runtime was
  stopped, and these drivers had neither answered the close nor used up its retries.
- `STOPPING`: check unresolved admissions, the stop barrier and retirement.
- `CLOSED` with delayed replacement: look for RX packets or TX build tokens still
  held by a consumer.
- `QUARANTINED`: inspect `LastError`. The port stays like this until deviced
  reports the end of its driver.

The core snapshot includes pool statistics, RX copy/drop counts and batch/run
cursors. Driver counters describe device traffic; buffer counters describe local
resource use. They answer different questions.

## Read the log

The session core logs why a session fails. Every line starts with
`NET-ADAPTER:` and names the device and the port. A failure gives two lines:

1. The reason. For a driver event it is the rule the event broke, with the
   operation, the id, the run and the record count of the event. For a control
   request it is the request with the status the driver answered, or the number
   of attempts that went unanswered.
2. What happens next: `failed in state S with error E, closing its session`,
   or `is quarantined in state S with error E, request R was not settled`.

States and requests are logged as numbers. The states are the values of
`enum NetAdapterState` in [session.h](../adapters/session/session.h), counted
from zero, and the requests are the operation ids of the
[contract](../../../protocols/contracts/netadapter.gr).

A stale or foreign message changes nothing and is not logged by the core. The
registry logs the first event of each attach that names another session than the
port has: `event O for session S generation G was dropped`. An event that arrives
before the reply to `open` is stored is dropped as well. That is normal and only
logged at trace level. What the session recovers from by sending again is logged as
a warning: a batch the driver did
not admit, a drain it failed, and a request that could not be sent. A fault
event of the driver is logged with its status, operation and batch before the
session closes.

A request cannot be sent when the ring of the driver is full or the driver has
ended. The port logs that once, for the first request that fails: `sending request
R failed: E, failed requests are sent again`. The next send that works gives
`sending works again after N failed sends`, which is a debug line. A session that
ends in between gives no second line, and the next one starts as a session whose
sends work.

The registry adds these lines, which start with `netadapter device=D port=P`:

| Line | When |
| --- | --- |
| `is running: instance=I mac=M mtu=N` | A session reached `RUNNING`. It says `is running again` while the port remembers a failure. |
| `link is up, S Mbit/s`, `link is down` | The status or the speed of the link changed. The speed is left out if the driver does not report one. Each session starts with a line for its first link. |
| `session ended: state=S error=E, reattach in T ms` | A session failed. The error of a driver fault is the status the driver sent. |
| `was removed: instance=I` | The device of the port is gone, or a replacement driver no longer has the port. Logged once for each instance. |
| `was removed: instance=I, its driver has no such device` | The driver answered `get_info` with `OS_ENOENT`. |
| `state=S error=E` | A port was quarantined, or its session failed while it was closing. |

The DHCP client logs `NET-DHCP: device D port P got the address ...` for a new
lease, with the router, the lease time and the DNS servers if the server named
any, `lost the address ...` with the reason, and `has no offer after N
DISCOVER messages`. The last one comes after four messages, and then at most
once in five minutes. A renewal that only extends the lease logs nothing.

## Regression coverage

| Tests | Scope |
| --- | --- |
| [net_buffers_test.c](../../../testing/net_buffers_test.c) | Pool layout, lease transitions, registration and completion accounting. |
| [net_adapter_test.c](../../../testing/net_adapter_test.c) | Session core, scheduler, packet flows and lifecycle using mock SHM. It also checks the log lines of a rejected event and of both ways into quarantine, and every deadline of `NetAdapterNextDeadline`. Run `packet_test.py --mutation-check` after a change to the session core. |
| [packet_test.py](../../../testing/netadapter/packet_test.py), [registry_test.py](../../../testing/netadapter/registry_test.py) | Direct packet APIs and service registry behavior, with the reattach and its delays, a driver that does not know its device, the removal of a device, the sleep of the worker and the log lines of the registry. Run `registry_test.py --mutation-check` after a change to the registry. |
| [netadapter_contract_test.py](../../../testing/netadapter_contract_test.py) | Generated protocol bindings and contract serialization checks. |
| [fake_test.c](../../../testing/netadapter/fake_test.c) | Software driver contract behavior. |
| [virtio_test.py](../../../testing/netadapter/virtio_test.py), [virtio_registry_test.sh](../../../testing/netadapter/virtio_registry_test.sh) | Virtio backend/session and registry checks. |
| [ipc_test.c](../../../testing/netadapter/ipc_test.c) | Boot test against a software driver in a separate process. |
| [virtio_ipc_test.c](../../../testing/netadapter/virtio_ipc_test.c) | Boot acceptance path through the real Virtio network driver. |
| [net/](../../../testing/net) | Host tests of the packet layer, Ethernet decoder, bridge and stack worker. Run `python3 testing/net/core_test.py`. |
| [Socket test guide](../../../testing/NETWORK.md) | Local socket RPC, shared pipes, notifications and full-pipe progress in QEMU. |

The host test targets are registered in [testing/CMakeLists.txt](../../../testing/CMakeLists.txt).
Boot suites are opt-in: `VALI_NET_TESTS`, `VALI_NET_ADAPTER_TESTS` and
`VALI_VIRTIO_NET_TESTS` default to off. The two adapter boot suites are mutually
exclusive because they install the same netd hook table. The packet stack
installs that table as well, so a build with one of the two suites starts the stack
without its hooks (see [main.c](../main.c)). The suites have the stack worker make
their registry calls
([registry_worker.h](../../../testing/netadapter/registry_worker.h)). Local socket tests can
be enabled independently. These suites exercise different boundaries; a passing
core test does not establish working DMA or end-to-end Internet sockets.
