# Internet sockets in the stack

[Documentation index](README.md)

Status: implemented in stage 3 of UDP bring-up. Stage 4 connects `sockets/`
to the layer, and only through one header. Stage T4 of TCP added stream sockets
to the layer (2026-12-23). "Stream sockets" at the end says what they add. The
sections before it describe datagram sockets. On the same day the request slot of
section 3 replaced the operation engine (`stack/api/operations/`), which carried
bind, connect, listen and close before.

The new layer, `stack/inet/`, sits between the socket manager and UDP. It owns
the stack side of every Internet socket: the UDP socket, the access to the two
shared pipes of the socket, and the request slot for bind, connect and listen.
The prefix is `NetInet`.

## What was checked in the sources

- Accepted risk: the worker uses the libds streambuffer functions on pipes
  the client can write, and those functions trust the shared `capacity` and
  spin on shared commit indices ([streambuffer.c](../../../librt/libds/streambuffer.c)),
  so a hostile client can stall the worker or make it write outside the
  mapping, the same exposure that [local.c](../sockets/domains/local.c) has on
  the socket monitor today.
- No libds function takes the capacity from its caller, so there is nowhere to
  pass netd's own copy in. The layer keeps that copy (from `socket.c`) and
  compares it with the shared header before it uses a pipe. A socket whose pipe
  header changed does not use either of its pipes again.
- libds gives the place of packet bytes in the ring with
  `streambuffer_packet_spans`, one span or two at the end of the ring. The layer
  copies payloads between the pipes and the frames through it, without a buffer
  in between.
- Both pipes are created with both MULTIPLE flags. The TODO in `socket.c`
  already says the send pipe needs only multiple writers and the receive pipe
  only multiple readers.
- `OSNotificationQueuePost` is one system call, `Syscall_HandleSetActivity`.
  The kernel marks the handle under a spinlock and never sleeps
  (`MarkHandle` in [set.c](../../../kernel/handles/set.c)). The worker may call it.
- Gracht replies can be sent later. `local.c` keeps the message with
  `gracht_server_defer_message` and answers from another job. The connect
  handler in [manager.c](../sockets/manager.c) only replies on failure and leaves
  the success reply to the domain.
- Sockets are destroyed only by the final-reference cleanup on the socket
  monitor (`__CleanupSockets`). It also runs when a process exits, and a socket
  can be shared between processes. So the layer has no call that closes all
  sockets of a client. Each socket is closed on its own.
- `NetOutputSend` reads the payload only during the call. It writes the frame into
  an adapter slot, or into a packet block if the link address of the next hop is
  still being asked for (see the top of
  [output.h](../stack/routing/output/output.h)). (Until 2026-12-23 the output
  engine could write the payload again after the call, and a waiting request
  copied it into a packet first.)
- `OsErrToErrNo` has no code for EADDRINUSE, EADDRNOTAVAIL, ENETUNREACH,
  EAFNOSUPPORT or EMSGSIZE. See "Limits and errors".

## 1. Send

The worker reads the send pipe itself ([send.c](../stack/api/inet/send.c)). The
socket manager only tells it which socket has data. No request is made per
datagram.

1. The client writes a datagram (`struct packethdr`, a `sockaddr_in` or none,
   the payload) into the send pipe and posts `IOSETOUT` on the socket handle,
   as it does today ([net.c](../../../librt/libos/services/net.c)).
2. The socket monitor gets the event and calls `NetInetSocketSendReady`. That
   sets the bit of the socket in a ready mask with one atomic OR. Only when the
   bit was clear does it wake the worker. The kernel already merges the posts
   of one handle until the monitor reads them.
3. The work source of the layer takes the whole mask with one atomic exchange
   and serves the sockets in it one per work item. For each socket it reads at
   most `SendBudget` (4) datagrams, then sets its bit again, so the socket is
   served again after the others that are ready.
4. For each datagram it takes the packet with `streambuffer_read_packet_start`
   (`STREAMBUFFER_NO_BLOCK`). It copies the `packethdr` and the address into
   worker memory with `streambuffer_read_packet_data` and checks them there, so
   the client cannot change them after the check. The payload stays in the
   pipe. Its one or two spans (`streambuffer_packet_spans`) go to
   `NetUdpSocketSendBytes`.
5. If the link address of the next hop is known, the payload is copied from the
   pipe straight into the adapter slot. If it is being asked for, the payload is
   copied into the frame that waits on the neighbor entry, and that frame is
   copied into a slot when the answer arrives. Either way the pipe is not read
   after `NetUdpSocketSendBytes`, and `streambuffer_read_packet_end` gives the
   space back at once.
6. `SendCompleted` lowers the in-flight count of the socket.

A datagram is built once. If the adapter reports that its frame never left (the
binding went away), it ends with that status and is lost, which UDP allows.

Backpressure. A socket has at most 16 datagrams under way (`SendsPerSocket`).
While a socket is at its limit, or UDP answers `OS_EBUSY`, the datagram stays in
the pipe, taken but not ended, and its read context is kept in the socket record.
The socket waits in `WaitMask`, and the end of any datagram of UDP puts the
waiting sockets back in the ready mask. That includes the datagrams of the DHCP
client and of closed sockets, since they use the same places in the bridge. If
UDP has nothing under way and still answers `OS_EBUSY` (the adapter has no slot,
or packet blocks or neighbor entries are used up), no completion will come to
retry it, so the datagram is dropped and counted. A full pipe blocks the client in
`streambuffer_write_packet_start`. The worker wakes it with a futex wake when
it frees space and `producer_wait_word` says a writer sleeps.

At most 4 datagrams wait for one silent host. A fifth takes the place of the
oldest, which ends with `OS_EBUSY`. It is counted and not kept for `SO_ERROR`.

A datagram that fails for good (no route, larger than the MTU, an address of
another family) is dropped. Its error is counted and kept as the last error of
the socket, which `NetInetSocketTakeError` takes the way `SO_ERROR` does. The
client's `send` returned long before, so it cannot get the error. A packet that
is not a datagram (lengths that do not add up, an address too short to name a
host) is dropped and counted as malformed. The libds framing keeps the next
packet readable. A datagram that UDP takes and that ends with an error later
keeps that error too.

## 2. Receive

Pushed by the worker ([receive.c](../stack/api/inet/receive.c)), without a
request from the client. A receive request would add a hand-over in each
direction per datagram, and the pipe already holds received datagrams until the
client reads them.

1. UDP calls the `Receive` function of the socket with a view of the frame.
2. A reserved `streambuffer` packet cannot be cancelled. The layer checks
   `payload` against the pipe buffer with `NetPacketCheckCopy` first, then
   takes room with `streambuffer_write_packet_start` (`STREAMBUFFER_NO_BLOCK`),
   writes the `packethdr` and a `sockaddr_in` of the source with
   `streambuffer_write_packet_data`, copies the payload with `NetPacketCopyTo`
   straight into the one or two spans from `streambuffer_packet_spans`, and
   commits with `streambuffer_write_packet_end` to wake any sleeping reader
   once per sleep. Without room, the datagram is dropped and counted with no
   payload copy. `NetInetOnReceive` releases `payload` right away.
3. The socket is marked in a worker-only notify mask. At the end of the pass
   the stack calls `OnPassEnd` of the layer (see
   [protocol-module-design.md](protocol-module-design.md)), which calls the
   `Notify` hook with `NET_INET_EVENT_RECEIVED` once for each marked socket.
   All datagrams of a socket in one pass cost one notification.

The socket manager turns `NET_INET_EVENT_RECEIVED` into `IOSETIN` on the
socket handle with `OSNotificationQueuePost`, which does not block, and
`NET_INET_EVENT_RESULT` into its own event. The stack does not include
`ioset.h`.

## 3. Bind, connect, close and options

UDP's port table belongs to the worker, so a bind or a connect is a request that
waits in the record of its socket until the worker runs it. The record has one
slot for it (`NetInetRequest_t` in
[inet-private.h](../stack/api/inet/inet-private.h)). No queue and no lock is
needed. [threading.md](threading.md#internet-sockets) lists the states of the
slot and who stores each of them.

- Request. `NetInetSocketBind` and `NetInetSocketConnect` check the address and
  take the slot with a compare and exchange. They write the request, store
  `QUEUED` and mark the socket in the ready mask, which wakes the worker if the
  bit was clear.
- Run. The worker runs the request before it looks at the send pipe
  (`NetInetRunRequest` in [control.c](../stack/api/inet/control.c)). It calls
  `NetUdpSocketBind` or `NetUdpSocketConnect`, and both end at once.
- Result. `NetInetDeliverResult` writes the status, stores `READY` and calls
  `Notify` with `NET_INET_EVENT_RESULT`. The manager then calls
  `NetInetSocketTakeResult`, which empties the slot, and sends the deferred
  reply. One request at a time per socket. A second one is refused with
  `OS_EBUSY` until the result is taken.
- Close. The final-reference cleanup calls `NetInetSocketClose`. It does not use
  the slot, since the slot can be full. It moves the record from `OPEN` to
  `CLOSING` with a compare and exchange and marks the socket. The worker then
  closes the UDP socket, frees the record and calls the `Released` hook of
  `sockets/`, which may then free the pipes and the socket. Until then the pipes
  stay mapped. A bind or connect that is still queued never runs, and a result
  that was not taken is dropped. The manager answers its deferred message with
  `OS_ECONNABORTED`.
- Options. `SetSocketOptionImpl` hands an option to the SetOption op of the
  domain. The Internet domain takes `SO_BROADCAST` there, and getsockopt
  reads `SO_ERROR` and `SO_BROADCAST` (see
  [broadcast-design.md](broadcast-design.md)).
  `getsockname` and `getpeername` use `NetInetSocketGetAddress`, which reads
  the address that the worker publishes. Each address with its port is packed
  into one 64-bit atomic, and a call returns only one of them, so a reader
  always sees a whole address. The worker stores it with release ordering, when
  it runs a bind or connect and after a send that bound the socket. A send can
  bind the socket on its own, so the copy cannot wait for a result. A bind or
  connect publishes before it stores `READY` with release ordering, so a caller
  that took the result reads the new address.
- Addresses. The layer reads and writes `struct sockaddr_in` of the C library
  as a `struct sockaddr`, with the port at offset 0 of `sa_data` and the IPv4
  address at offset 2 (`NET_INET_SOCKADDR_PORT` and `NET_INET_SOCKADDR_ADDRESS`
  in [inet-private.h](../stack/api/inet/inet-private.h)). The host tests cannot
  include the C library, so the offsets are named there, and the target build
  checks them against `struct sockaddr_in` with `_Static_assert` in control.c.

## 4. Threads and lifetime

| Object | Created by | Freed by | Touched by |
| --- | --- | --- | --- |
| `Socket_t` and its pipes | Manager, socket RPC | Manager, after the `Released` hook | Manager under `g_socketExecution`. The client maps the pipes. |
| Send pipe contents | Client writes | Worker reads | Worker only, from open to `Released`. The manager stops reading Internet pipes. |
| Receive pipe contents | Worker writes | Client reads | Worker only, from open to `Released` |
| Inet socket record | `NetInetSocketOpen`, any thread: a compare and exchange of `State` from `FREE` to `OPENING` | Worker, right before it calls the `Released` hook | Setup fields: opener, before it stores `OPEN`. The request slot: by its own state. The rest: worker. |
| UDP socket | Worker, at the first bind, connect or send | Worker, when it serves the closed socket | Worker only |
| Packet block of a frame that waits for a neighbor | Worker | Worker, when the frame is sent or given up | Worker only |
| Deferred Gracht message | Manager, on bind or connect | Manager, on reply or close | Manager |
| Ready mask | `NetInetSocketSendReady`, a request or a close, atomic OR, any thread | Worker, atomic exchange | Atomics |
| Notify mask, wait list | Worker | Worker | Worker only |
| Request slot | Manager writes the request, then stores `QUEUED` | Worker writes the result, then stores `READY`. The manager takes it. | Release and acquire on the state |

The layer has no lock. The worker never waits for the manager, and the manager
never waits for the worker. A ready bit that is set late, after the record was
freed, finds a record without a socket and is ignored. If the slot has a new
socket by then, the worker looks at its pipe once for nothing.

A client that exits mid-operation: the kernel closes its references, the
cleanup closes each socket, and the rules of close apply. A bind or connect
that ran already has its result dropped with the record.

A runtime stop with open sockets, which only the tests do: `Quiesce` of the layer
moves every open socket to `CLOSING`, `Released` reaches the manager for each
socket, and the manager drops its pointer to the layer. An open that runs at the
same time is refused, or its socket is closed like the others.

The UDP socket is opened lazily because it can only be opened on the worker,
and socket creation answers at once. UDP gets 80 socket records: 64 for the
open sockets and 16 for closed ones whose datagrams are still in the output
engine. So the lazy open cannot fail for lack of a record.

`NetworkRuntimeGetInet` gives the layer while the runtime is running, and NULL
otherwise.

## 5. The interface for stage 4

[stack/inet/inet.h](../stack/api/inet/inet.h) includes only `os/osdefs.h`,
`os/types/net.h` (for `struct sockaddr`) and `ds/streambuffer.h`. It hides UDP,
TCP and the packet API.

| Function | Use |
| --- | --- |
| `NetInetSetHooks` | Gives the layer `Notify(key, event)` and `Released(key)`. Both run on the worker and must not block. Refused once a socket exists. |
| `NetInetSocketOpen` | Takes the socket kind (`NET_INET_SOCKET_DATAGRAM` or `NET_INET_SOCKET_STREAM`), the socket key (the handle ID) and both pipes (`NetInetPipe_t`, the ring and the capacity netd gave it), and returns a reference. |
| `NetInetSocketClose` | Closes the socket. `Released` follows. |
| `NetInetSocketBind`, `NetInetSocketConnect` | Take a request ID and a `sockaddr`. `OS_EOK` means accepted, and the result follows. |
| `NetInetSocketTakeResult` | Returns the request ID and status of a finished bind or connect, or `OS_ENOENT`. |
| `NetInetSocketSendReady` | Marks the send pipe as having data. |
| `NetInetSocketGetAddress` | Copies the local or the peer address. |
| `NetInetSocketTakeError` | Takes the last error and clears it. |

All may be called from any thread. `main.c` hands the layer from
`NetworkRuntimeGetInet` to the manager after `NetworkRuntimeStart`. A connected
socket must publish a peer value in `OSSocketSendState.Peer`, or the client's
send without an address fails with `ENOTCONNECTED`. That is stage 4 work.

## 6. Where the code lives

| File | Contents |
| --- | --- |
| `stack/inet/inet.h` | The interface above. |
| `stack/inet/inet-module.h` | What the stack sees: the settings, `NetInetAdd` and the counters. The runtime and the tests include it. |
| `stack/inet/inet-private.h` | Records and masks, shared by the files below. |
| `stack/inet/inet.c` | `NetInetAdd`, the module and its work source, socket open, close, release and pipe checks. |
| `stack/inet/control.c` | The request slot for bind, connect and listen, lazy UDP socket open, published addresses and socket options (`SO_BROADCAST`, `SO_ERROR`). |
| `stack/inet/send.c`, `receive.c` | The two data paths, on the libds streambuffer functions. |

Include rules: `inet` may include `types`, `util`, `packet`, `tables`,
`output`, `core/module.h`, `ipv4`, `transport`, `udp` and `tcp`. `runtime`
includes `inet`. `sockets` may include `stack/inet/inet.h` and nothing else from
the stack. `NetProtocolsAdd` calls `NetInetAdd` after `NetTcpAdd`, which adds the
`inet` module.

## 7. Limits and errors

| Setting | Value | Why |
| --- | --- | --- |
| Inet sockets | 64 | Each socket has one bit in the 64-bit masks of the layer. |
| UDP `MaxSockets` | 65 | 64 of the layer and one of the DHCP client. A closed socket frees its record at once. |
| Datagrams under way per socket (`SendsPerSocket`) | 16 | At most 4 wait for one neighbor, so a server can answer at least 3 silent clients and still reach the others. |
| Datagrams per work item (`SendBudget`) | 4 | The sockets that are ready take turns. |

| Failure | oserr_t | errno | POSIX |
| --- | --- | --- | --- |
| Port in use, every ephemeral port in use | `OS_EADDRINUSE` | EADDRINUSE | EADDRINUSE |
| Bind to an address this host does not have | `OS_EADDRNOTAVAIL` | EADDRNOTAVAIL | EADDRNOTAVAIL |
| Already bound, bad address, zero peer port | `OS_EINVALPARAMS` | EINVAL | EINVAL |
| Not IPv4 | `OS_EAFNOSUPPORT` | EAFNOSUPPORT | EAFNOSUPPORT |
| Connect without a route | `OS_ENETUNREACH` | ENETUNREACH | ENETUNREACH |
| Connect, no usable interface | `OS_EHOSTUNREACHABLE` | EHOSTUNREACH | EHOSTUNREACH |
| Bind or connect while one waits, no socket record | `OS_EBUSY` | EBUSY | EALREADY, ENOBUFS |
| Socket closed while a bind or connect waits | `OS_ECONNABORTED` | ECONNABORTED | |
| Datagram larger than the MTU | `OS_EMSGSIZE`, kept for `SO_ERROR` | EMSGSIZE | EMSGSIZE |

Stage 4 added six codes to libos, and the stack returns them where the
meaning is known (see "Decisions" below).

## 8. Tests

`testing/net/inet_test.c` builds the layer with UDP, TCP and the real
pipes (libds `streambuffer.c` compiled on the host), and plays the client with
libds itself, so a change of the pipe format fails the test.

- Send: datagrams reach the adapter with the right ports and payload,
  addressed and connected, across the pipe wrap, and the pipe space is free
  right after. A datagram that waits for ARP is copied out first. Malformed
  packets, short and long addresses, control data, another family. The limit
  per socket, the turns of the work item budget, the wait for room and its end
  on `SendCompleted`, the drop when nothing is in flight, errors kept for
  `NetInetSocketTakeError`, including one that comes after UDP took the
  datagram.
- Receive: datagram and source address read back with libds, the wrap, a full
  pipe, one notification per socket at the end of a pass that received
  several of its datagrams, the futex wake only with a sleeping reader.
- Published addresses: a socket thread that took the result of its bind
  reads the bound port, against the worker on its own thread.
- `OnPassEnd` of the stack: once per pass that ran an item, in module order,
  and not for modules without it (`stack_lifecycle_test`).
- A pipe whose shared `capacity` no longer matches netd's copy is not used.
- Open, close, the record limit, hooks, stale references. Bind and
  connect results, one at a time, results dropped on close, lazy UDP open,
  published addresses after an implicit bind.
- Lifetime: `Released` only after the UDP socket is closed, held datagrams of
  a closed socket, record reuse, shutdown with open sockets.
- Threads (`core_test.py --tsan`): socket threads that open, bind, send and
  close, against a worker thread that runs passes and finishes transmits.
- `streambuffer_packet_spans` has its own cases in
  `testing/streambuffer_rollover_test.c`, also across counter rollover.

## Per-datagram cost

| | Send | Receive |
| --- | --- | --- |
| Copies of the payload | Sent at once: 2, client to pipe and pipe to adapter slot, 1 in netd. Waiting: 3, the extra one from the pipe into a packet block. | 2: adapter buffer to pipe, pipe to client. 1 in netd. |
| Locks | None new. The registry lock of `TxAcquire` and `TxSubmit` exists already. | None |
| Allocation | None. A waiting datagram takes a block from the fixed packet pools. | None |
| Wakeups | Monitor once per burst. Worker once per burst. A blocked client writer once per sleep. | A sleeping reader once per sleep. |
| System calls | Client `IOSETOUT` post (existing client code). One worker wake write per burst. A futex wake only for a sleeping writer. | At most one futex wake per reader sleep, and one `IOSETIN` post per socket per pass. |
| Batched | Up to 4 datagrams per socket per work item, one wake for many posts. | All datagrams of a socket in one pass. |

## Open questions

None. One `IOSETIN` per socket per pass comes from `OnPassEnd` of the module
interface, which the owner approved.

## Stage 4: the socket manager side

Status: approved on 2026-12-01, with the decisions listed at the end, and
built. Part B1 holds the error codes, the libos changes and the pipe options,
part B2 the sockets/ side. "As built" at the end lists where the code differs
from this text. Every statement was checked in the sources. Four points
differ from the text above or from the stage 4 brief:

- libc has no `poll`. Clients wait with `ioset`, which works as it is.
- Bind is answered at once in `sys_socket_bind_invocation`. An Internet bind
  ends on the worker, so it needs a deferred reply.
- Section 1 calls `NetInetSocketSendReady` before the monitor takes
  `g_socketExecution`. An event names only the handle, and only the socket
  tree, under the lock, turns that into a reference. See question 2.
- Section 4 says the manager drops the layer when the runtime stops. Only host
  tests stop it, and they do not run the manager. netd keeps the pointer.

### Flow of each call

The RPC handlers hold `g_socketExecution` from `__SocketRequestBegin` to their
reply. The monitor holds it while it handles one batch of events. Calls into
`inet.h` under it take no lock. [threading.md](threading.md) lists the lock order
of netd. `main.c`
calls `NetworkManagerSetInet(NetworkRuntimeGetInet())` after the runtime
started. It sets the hooks and keeps the pointer under the lock. Without a
layer, an AF_INET socket is refused as today.

| Call | Runs on | What happens | Reply |
| --- | --- | --- | --- |
| create | RPC job | `SocketCreateImpl` makes the pipes. The manager adds the handle to the socket set and the tree, then calls `DomainAllocateAddress`. For AF_INET it checks `SOCK_DGRAM` and protocol 0 or 17 and calls `NetInetSocketOpen` with the handle ID as key and both pipes. | At once |
| bind | RPC job | The domain defers the message, takes the next request ID of the socket and calls `NetInetSocketBind`. A refusal is answered at once. | Monitor, on `IOSETCTL` |
| connect | RPC job | As bind, with `NetInetSocketConnect`. On success the monitor stores the handle ID of the socket in `OSSocketSendState.Peer` (release) before it answers. The worker ignores `packethdr.destination`, so any value other than `UUID_INVALID` (0) works. | Monitor, on `IOSETCTL` |
| send | Client, then monitor | The client writes the pipe and posts `IOSETOUT`. The monitor calls `NetInetSocketSendReady`. The worker reads the pipe. | None |
| receive | Worker, then client | The worker writes the pipe. `Notify` posts `IOSETIN`, once per socket per pass. | None |
| getsockname, getpeername | RPC job | `NetInetSocketGetAddress`. It writes `sa_len`, which the reply uses. | At once |
| `SO_ERROR` | RPC job | `NetInetSocketTakeError`. `OsErrToErrNo` and `errno` turn it into an errno value, returned as an `int`. | At once |
| `SO_BROADCAST` | RPC job | `NetInetSocketSetBroadcast` and `NetInetSocketGetBroadcast`. The worker gives the value to UDP before the next datagram or connect. | At once |
| close | Monitor | Final-reference cleanup, below. | `ECONNABORTED` for a waiting bind or connect |

listen, accept and socketpair on an Internet socket return `OS_ENOTSUPPORTED`.

### Hooks and deferred replies

The key is the 32-bit handle ID. Each hook makes one `OSNotificationQueuePost`
on it, with an `OSHandle_t` on the stack that holds only the ID, which is all
that call reads. The kernel marks the handle under a spinlock and never sleeps.
A failed post is logged with the key. The hooks touch nothing else.

| Hook | Posts | Seen by |
| --- | --- | --- |
| `Notify`, `NET_INET_EVENT_RECEIVED` | `IOSETIN` | Client I/O sets. netd does not subscribe `IOSETIN` on Internet sockets. |
| `Notify`, `NET_INET_EVENT_RESULT` | `IOSETCTL` | The monitor. A client set that subscribed `IOSETCTL` sees an extra event. |
| `Released` | `IOSETSYN` | The monitor. No client holds a reference by then. |

A domain with the new `Events` operation joins the set with `IOSETOUT`,
`IOSETCTL` and `IOSETSYN`. The others keep `IOSETOUT` and `IOSETCREDIT`, and
their path stays as it is. For an Internet socket the monitor calls `Events`
under the lock. It handles `IOSETCTL` first: `NetInetSocketTakeResult`, a check
of the request ID, the peer for a connect, the deferred reply and its free.
Then `IOSETOUT` with `NetInetSocketSendReady`, and `IOSETSYN` last, since it
may free the socket.

A post still arrives after the last client reference is gone. netd subscribed
with the resource ID of its own resource, so the subscription follows the
registration and only `IOSET_DEL` ends it (`__ResolveGrantTable` in
[set.c](../../../kernel/handles/set.c)). `MarkHandle` takes a resource ID
that has no references left.

Close. On `DESTROY` from `__CleanupSockets`, the Internet Disconnect calls
`NetInetSocketClose`, answers a waiting bind or connect with
`OS_ECONNABORTED`, sets `CLOSING` and returns `OS_EINPROGRESS`, and the
manager leaves the socket in the tree and the set. No client reference is
left, so no RPC finds it. On `IOSETSYN` the domain sets `RELEASED` and repeats
the `DESTROY`, which now frees the socket the normal way. A `Released` before
close (a runtime stop, tests only) sets `RELEASED` early. The handle joins the
set before `NetInetSocketOpen`, so a failed `IOSET_ADD` cannot leave a stack
socket whose `Released` nobody hears.

### Changes outside netd

| File | Change | Why |
| --- | --- | --- |
| `librt/libos/include/os/osdefs.h` | `OS_EADDRINUSE`, `OS_EADDRNOTAVAIL`, `OS_ENETUNREACH`, `OS_EMSGSIZE`, `OS_EAFNOSUPPORT` and `OS_EWOULDBLOCK` before `__OS_ECOUNT` | The POSIX errno of bind, connect and `SO_ERROR`. Appended, so no value moves. Code that checks `< __OS_ECOUNT`, such as the adapter session, is rebuilt with it. |
| `librt/libos/error_codes.c` | Map them to `EADDRINUSE`, `EADDRNOTAVAIL`, `ENETUNREACH`, `EMSGSIZE`, `EAFNOSUPPORT` and `EAGAIN` | `OsErrToErrNo`. The table is filled with zeros, so a missing row would read as `EOK`. |
| `librt/libos/services/net.c` | Keep the domain in `struct Socket`, and post no `IOSETCREDIT` after a receive on an AF_INET socket | That post costs the client a system call per received datagram, and nobody subscribes to it. |
| `librt/libos/services/net.c` | The two non-blocking bugs of decision 8 | A non-blocking UDP client gets a wrong result today. |

`SOL_SOCKET` needs no change. [net.h](../../../librt/libos/include/os/types/net.h)
defines it as 0xffff, and `inet/socket.h` includes that header.

Nothing changes in `protocols/`, libds, libgracht or the kernel.

### New mechanisms

| Mechanism | Why nothing existing does the job | Cost per datagram |
| --- | --- | --- |
| Worker to monitor: `IOSETCTL` for a result and `IOSETSYN` for `Released`, posted on the socket handle, which Internet sockets subscribe | The hooks may not take `g_socketExecution` and cannot find the socket. The kernel queue already wakes the monitor per handle and merges posts. Only the meaning of the two bits is new. | None. One post per bind, connect and close. |
| Deferred free: `OS_EINPROGRESS` from Disconnect, and the domain states `OPEN`, `CLOSING` and `RELEASED` | The manager frees in one step today, but the pipes stay mapped until `Released`. | None |
| Domain operations `Events` and `GetOption`, NULL in the other domains | manager.c and socket.c reach a domain only through its operation table. | None. One `Events` call per monitor wake. |
| Bind replies like connect: the handler answers a failure, the domain a success. local.c then sends its own success reply. | An Internet bind ends on the worker. | None |
| The Internet domain record: the reference, the two state enums, the next request ID and the deferred message, allocated per bind or connect as local.c does | The stub in internet.c has only the operation table. | None |
| The six error codes | See above. | None |

Small additions that carry no new behavior: `SocketPipe_t.Capacity` for
`NetInetPipe_t`, and `NetworkManagerSetInet`. The per-datagram costs of stage 3
stand. The monitor does one lookup and one `NetInetSocketSendReady` per wake.

### Errors by call

| Call | errno |
| --- | --- |
| socket | `EAFNOSUPPORT` for `AF_INET6`. `ENOTSUP` for another type, a protocol other than 0 or 17, or no stack. With 64 sockets open the domain turns `OS_EBUSY` into `OS_EBUFFER`, so `ENOBUFS`. |
| bind | `EADDRINUSE`, `EADDRNOTAVAIL`, `EINVAL` (bound already, bad address), `EAFNOSUPPORT`, `EBUSY` (a bind or connect waits), `EINPROGRESS` (a connect runs), `ECONNABORTED` (closed while waiting). |
| connect | `ENETUNREACH`, `EHOSTUNREACH`, `EINVAL` (port 0), `EAFNOSUPPORT` (also `AF_UNSPEC`), `EADDRINUSE` (no ephemeral port), `EBUSY`, `ECONNABORTED`, `EACCES` (a broadcast address without `SO_BROADCAST`). |
| send, sendto | `ENOTCONN` from the client without an address. Later failures go to `SO_ERROR`: `EMSGSIZE`, `ENETUNREACH`, `EHOSTUNREACH`, `EAFNOSUPPORT`, `EISCONN` (an address on a connected socket), `EINVAL`, `EACCES` (a broadcast address without `SO_BROADCAST`). |
| recv, recvfrom, getsockname, close | None new. |
| getpeername | `ENOTCONN`. |
| getsockopt | `SO_ERROR` as above, and `SO_BROADCAST`. Other options `ENOTSUP`. |
| setsockopt | `SO_BROADCAST`, with `EINVAL` for a value shorter than an `int`. Other options `ENOTSUP`. |
| listen, accept, socketpair | `ENOTSUP`. |

### Tests

Host, both with `--mutation-check`. `testing/net/inet_domain_test.c`, run by
`core_test.py`, builds internet.c on the real layer and UDP, with stubs that
record replies and posts: the bit of each hook, deferred bind and connect, the
peer only after a good connect, close with a waiting request, no free before
`IOSETSYN`, `SO_ERROR` as errno and the refusals. `testing/socket_manager_test.py`
builds manager.c, socket.c, domains.c, local.c and internet.c with kernel and
Gracht stubs, as `socket_io_test.py` does for local.c: the subscription per
domain, the `Events` dispatch, the deferred free, both bind replies and an
unchanged local domain. The existing socket, errno and stack tests get the new
codes.

Target, stage 5. `testing/net/udp_guest.c` is the `udptest` service of images
with `VALI_NET_TESTS`. The runner gives the guest 10.0.2.15 through the DHCP
client of netd. It echoes on 10.0.2.15:7,
connects to 10.0.2.2:9000 and sends, waits in an `ioset`, and checks the
addresses, `SO_ERROR` and the error cases. `testing/net/udp_boot.py` boots it
like `ping_boot.py`, with its frame helpers, and checks echoes up to the MTU
and the guest's own datagram on AMD64 and generic AArch64. RPi4b gets the
normal boot check.

### Decisions

The owner approved every mechanism and outside change above, and decided:

1. The hooks post `IOSETCTL` and `IOSETSYN` on the socket handle.
2. `NetInetSocketSendReady` runs under the lock, once per monitor wake.
3. Both domains get the pipe options: `MULTIPLE_WRITERS` on send pipes and
   `MULTIPLE_READERS` on receive pipes. netd reads a send pipe and writes a
   receive pipe from one thread, so its commits never wait for another one.
4. The stack makes the new codes where their meaning is known. The port table
   gives `OS_EADDRINUSE`. UDP bind gives `OS_EADDRNOTAVAIL` for an address
   this host does not have. Path selection gives `OS_ENETUNREACH` when no
   route matches. The MTU checks of the output engine, the IPv4 builder and
   UDP give `OS_EMSGSIZE`. The family checks of UDP and of the layer give
   `OS_EAFNOSUPPORT`.
5. `OS_EAFNOSUPPORT` is the fifth code, and `OS_EWOULDBLOCK` the sixth.
6. The engine client is 0 for every socket. (2026-12-23: the engine is gone, and
   the client argument with it. See section 3.)
7. local.c writes only into the receive pipe of a local socket. A
   `packethdr.destination` that names another socket is dropped.
8. The two libos bugs are fixed in stage 4: a non-blocking receive on an empty
   datagram pipe returns -1 as an `oserr_t` (`__RecvMessage` clears
   `STREAMBUFFER_ALLOW_PARTIAL`, then tests it), and a non-blocking send to a
   full pipe returns `OS_EOK` without a byte count (`__SendPacket`). Both now
   return `OS_EWOULDBLOCK`, a sixth code that maps to `EAGAIN`. A datagram
   larger than the pipe returns `OS_EMSGSIZE`. A packet without a packethdr,
   and a blocking read on a disabled pipe, return `OS_ELINKINVAL` (`ENOLINK`).

### As built

Part B2 follows the text above, with these differences:

- A closing socket ignores `IOSETOUT` and `IOSETCTL`.
- The domain state `RELEASED` also covers a socket that was never opened in
  the stack, so a failed open is freed at once and no fourth state is needed.
- socket.c splits the destroy into `SocketDisconnectImpl` and
  `SocketDestroyImpl`. The manager takes the socket out of the tree as
  before, then disconnects it. When the domain answers `OS_EINPROGRESS`, the
  socket goes back into the tree and stays in the set. Otherwise it leaves
  the set and is freed, so a local socket goes through the same steps as
  before, with the removal from the set after the disconnect.
- The manager refuses to pair sockets of two domains (`OS_EINVALPARAMS`).
  Before, the domain of the first socket paired a local socket with any other.
- `socket(AF_INET6, ...)` gives `OS_EAFNOSUPPORT`.
- A bind of a connected Internet socket gives `EINPROGRESS` from the manager's
  own check, where POSIX has `EINVAL`. listen on an Internet socket succeeds
  without effect, and accept then fails with `ENOTSUP`. Both are older rules
  of the manager for every domain.
- The host tests run the domain and the manager on a fake layer
  (`testing/net/inet_layer_fake.c`), which makes results, received data and
  releases happen when a test says so. `testing/socket_manager_test.py` builds
  `testing/net/inet_domain_test.c` and `testing/socket_manager_test.c` with the
  C library headers of Vali, which the netd headers of `sockets/` need.
  `testing/net/inet_test.c` keeps testing the layer itself, and the stage 5
  QEMU run tests both together.

## Stream sockets

Status: built in stage T4 of [tcp-design.md](tcp-design.md), which gives the
reasons. The socket manager does not use them yet. That is stage T5.

A socket opened with `NET_INET_SOCKET_STREAM` runs on TCP. Its pipes carry plain
bytes and are the buffers of the connection. The code is in
[stream.c](../stack/api/inet/stream.c), and the calls that other threads make
are in `inet.c` and `control.c`.

### Calls and events

| Call | What it does | Answer |
| --- | --- | --- |
| `NetInetSocketBind`, `NetInetSocketConnect` | As for a datagram socket. The slot of a connect stays `PENDING` until its handshake ended. | Request slot, `RESULT` |
| `NetInetSocketListen` | A request like a bind (`NET_INET_REQUEST_LISTEN`) | Request slot, `RESULT` |
| `NetInetSocketNextIncoming` | Takes a connection of a listener, found by a scan of the records | At once |
| `NetInetSocketOpenIncoming` | Gives the connection its pipes. TCP then answers the peer. | Request slot of the new socket with request ID 0, `ACCEPTABLE` |
| `NetInetSocketRefuseIncoming` | Gives the connection back. Nothing is sent. | At once |
| `NetInetSocketSendReady` | Marks the socket in the ready mask | At once |
| `NetInetSocketReceiveCredit` | Marks the socket in the credit mask. TCP sends the new window when it is worth a segment. | At once |
| `NetInetSocketShutdown` | Sets direction bits in the record, then marks the socket in the ready mask | At once |
| `NetInetSocketClose` | Sends the rest of the send pipe, then the end of the stream. Unread bytes or broken pipes reset the connection. | `Released`, when TCP needs the pipes no more |

`NET_INET_EVENT_ENDED` says that no more bytes come: the peer closed, an error
ended the connection, or the client shut its receive side down. It can come more
than once.

### The states of a record

A socket is in `CLOSING` between its close and `Released`. That is short for a
datagram socket, but a stream socket stays there until TCP needs the pipes no
more. An incoming connection has three states of its own. `INCOMING` waits for a
caller, `OFFERED` belongs to the caller that took it, and `REFUSED` waits for the
worker to drop it. [threading.md](threading.md) has the table of who may touch a record
in which state.

A connection takes one of the 64 records from its SYN on. The caller must open
or refuse every connection it took, also after it closed the listener. The
record has no other way back.

### Cost per segment

| | Send | Receive |
| --- | --- | --- |
| Copies in netd | 1, pipe to adapter slot. 1 more when the segment has to wait for a neighbor. | 1, adapter buffer to pipe |
| Locks | None new | None |
| Allocation, IPC | None | None |
| Wakeups | Worker once per burst. A sleeping writer at most once per acknowledgment. | A sleeping reader at most once per segment |
| System calls | As for a datagram | One `IOSETIN` post per socket per pass |

A new connection costs a scan of at most 64 records for a free one, and one scan
per `NetInetSocketNextIncoming`. It takes no lock in the layer.
