# Service architecture

[Documentation index](README.md)

## Service boundaries

```mermaid
flowchart TB
    APP[Application and socket runtime] -->|sys_socket control RPC| SM
    APP <-->|Shared send and receive pipes| LOCAL
    APP <-->|Shared send and receive pipes| STACK
    DEV[Device service] -->|Protocol discovery and removal| REG
    subgraph NETD[netd process]
        SM[Socket manager] --> LOCAL[Local socket domain]
        SM --> INET[Internet domain: AF_INET UDP]
        IFCFG[Interface configuration: ifconfig and DHCP core] -->|control.h and udp.h| STACK
        INET -->|Control and pipe handoff| STACK[Packet stack worker: base, routing, wire, core, protocols, api]
        STACK <--> HOOK[In-process frame consumer hooks]
        REG[Adapter registry] --> CORE[Per-port session core]
        CORE --> BUF[TX and RX pool manager]
        CORE --> IPC[Per-port Gracht client]
        HOOK <--> REG
    end
    IPC <-->|ctt_netadapter metadata| DRIVER[Network controller driver]
    BUF <-->|Shared Ethernet frame storage| DRIVER
    DRIVER <--> NIC[Network hardware]
```

The socket manager and adapter manager stay separate inside netd, joined by the
in-process packet stack. Frame consumers plug into the adapter hooks directly.
Both the IPC and Virtio test suites rely on that path instead of the socket RPC
layer. At startup, [main.c](../main.c) calls [runtime/runtime.c](../runtime/runtime.c)
to build the layered stack (`stack/base`, `stack/routing`, `stack/wire`,
`stack/core`, `stack/protocols`, `stack/api`), add ARP, IPv4, ICMP, UDP, TCP,
the Internet socket layer (`stack/api/inet/`) and the control
module (`stack/api/control/`), and then attach interface configuration in
[ifconfig/](../ifconfig/ifconfig.h) on top of `control.h` and `udp.h`. `ifconfig`
brings each Ethernet adapter up and drives a pure DHCPv4 client core
(`ifconfig/dhcp/`) to install IPv4 addresses and routes at runtime. `AF_INET`
datagram (`SOCK_DGRAM`) sockets live in [internet.c](../sockets/domains/internet.c)
on top of `stack/api/inet/inet.h`. The stack worker reads each socket's send pipe
and writes its receive pipe directly, while bind and connect run asynchronously
on the worker with deferred Gracht replies. The layer has stream sockets on TCP,
but no client can open one yet. IPv6 is not implemented.

The device service reports the device UUID and driver endpoint. netd creates one
session per device port. The controller driver implements hardware queues,
interrupts and DMA mappings. netd supplies Ethernet frame storage and tracks when
it can read, write or reuse that storage.

## Protocols and data paths

| Interface | Direction | Purpose |
| --- | --- | --- |
| [sys_socket](../../../protocols/net.gr) | Socket clients to netd | Create, pair, bind, listen, connect, accept, query and close sockets. |
| [sys_netconfig](../../../protocols/netconfig.gr) | Any client to netd | Read the configuration of each network interface: state, address, router, DNS servers and lease time. It changes nothing. |
| [sys_device](../../../protocols/device.gr) | netd to device service; events back to netd | Subscribe to device changes and discover `SERVICE_CTT_NETADAPTER_ID`. A `device_update` with connected false removes the ports of a device. |
| [ctt_netadapter](../../../protocols/contracts/netadapter.gr) | netd to controller; replies/events back to netd | Capabilities, sessions, pool registration, run control, batch submission and completion recovery. |
| `NetworkAdapterRegistry*` | Other code inside netd | Transmit frames, install callbacks, return packets and request lifecycle changes. |

Socket payloads use shared stream buffers created by [socket.c](../sockets/socket.c).
The client-side pipe and notification code is in [libos/services/net.c](../../../librt/libos/services/net.c).
The socket RPC returns the socket handle and two SHM handles. For local
sockets, the socket monitor transfers outgoing data into the destination
socket's receive pipe. For `AF_INET` UDP sockets,
[internet.c](../sockets/domains/internet.c) passes both pipe mappings to
`stack/api/inet/inet.h` so the stack worker reads outgoing datagrams from the send
pipe and writes received datagrams directly into the receive pipe.

Adapter payloads use different SHM pools. Gracht messages contain pool handles,
packet offsets, lengths and identifiers, not Ethernet frame bytes. Queue zero
and one segment per packet are the ABI 3 model. Frames start at the destination
MAC address and exclude preamble and FCS. MTU describes payload size; netd adds
the 14-byte Ethernet header when sizing usable frame storage. Driver headers,
alignment padding and tailroom are outside that frame area.

## Execution contexts

[Threads and locks](threading.md) lists every thread of netd, the callers of
each adapter callback and the order of a stop. This section summarizes the two
subsystems.

### Socket manager

[manager.c](../sockets/manager.c) protects complete socket operations with the recursive
`g_socketExecution` mutex. It covers socket lookup through last use, including
peer lookups and destruction. Code takes it before a socket's `SyncObject`.
Recursion is needed because accepting a local connection creates and pairs a
socket through manager functions.

The `SocketMonitor` thread waits on an OS notification queue. For local
sockets, `IOSETOUT` makes a sender runnable and `IOSETCREDIT` wakes senders
waiting for space in a receiver. Queue links are embedded in socket objects,
and duplicate notifications do not allocate more work entries. Each monitor
pass handles bounded work and posts a new notification if runnable sockets
remain. For `AF_INET` datagram sockets, the monitor forwards `IOSETOUT`,
`IOSETCTL` (completed bind or connect results) and `IOSETSYN` (stack release
during teardown) to `DomainEvents` in
[internet.c](../sockets/domains/internet.c). Bind and connect defer their
Gracht replies and run asynchronously on the stack worker. The stack worker
posts `IOSETIN` directly on the socket handle when datagrams arrive in the
receive pipe.

Local stream, datagram and sequenced-packet transfers use nonblocking pipe
operations inside netd. A full destination pipe queues the unfinished data on the
sender and puts it on the receiver's wait list. Other sockets can then progress.
This wait list is independent of adapter batch and completion limits.

### Adapter manager

The stack worker talks to all drivers. It reads their messages as a work source of
its pass and sends requests to them after the pass
(`NetworkAdapterRegistryRunMessage` and `NetworkAdapterRegistryEndPass` in
[registry.c](../adapters/registry/registry.c)). The registry has no job of its own.
Each port has a dedicated Gracht client, and the clients are in the event set of
that worker. The shared registry lock (`g_lock` in
[registry-lock.c](../adapters/registry/registry-lock.c)) serializes public API calls,
driver messages, session state changes and callbacks. The worker takes it once for
each message and once for each port that it visits after the pass, and releases it
before the next one. The lock is handed to waiting callers in order. A
caller on another job, for example a device event, therefore waits for one message
or one visit at most. A visit is limited by `NET_ADAPTER_REQUEST_BUDGET` requests,
plus the consumer callbacks they trigger. A driver attach, which creates a Gracht client
and the adapter, also runs inside one such section.
`NetworkAdapterRegistryGetLockStats` reports the wait of callers (counted
without a clock reading unless the lock was taken) and the longest visit of the
worker.

Public functions perform local actions under that lock, such as reserving a TX
slot, queuing a frame or setting a stop flag. The worker sends the resulting
protocol requests. Lifecycle API success means the request was recorded; it does
not mean a remote stop or close has completed.

A pass reads up to 16 driver messages (`NET_ADAPTER_MESSAGE_QUOTA`), one at a time,
and the ports take turns. It reads none while the bridge has room for fewer than 40
more received frames. One message can report 39, and the record of the frame that the
stack took last is not free yet. After the pass the
worker visits the ports that changed or whose deadline has come: it attaches a
waiting driver, sends up to 16 requests and checks cleanup. A port with a session is
visited at least once per second. Nothing blocks waiting for an RPC reply. The
worker waits on client descriptors and an explicit wake event. It sleeps until
the next deadline of a port or of the stack, and at most 100 ms. A port with more
requests than its budget, or a message that is left, causes an immediate next round.
Retry deadlines use monotonic time.

The core `NetAdapter*` API has no internal locks. Its callers must serialize all
access. Host tests can drive it directly without the service or Gracht transport.
Production callers use the synchronized `NetworkAdapterRegistry*` wrappers.

## Consumer integration

Install a `NetworkAdapterRegistryHooks_t` through
`NetworkAdapterRegistrySetHooks`. It supplies `ReceivePacket`, `Transmitted`,
`Link`, `State` and `Removed` hooks for all ports, and a
`Context` that the registry passes as the first argument of every hook. Each
hook also gets the device UUID, the port number and the instance identity of the
adapter session. The instance never repeats, so a replaced driver on the same
device and port is a different instance.

Installing the hooks replays every port that has a session: its `State`, then
its `Link` if the driver has reported one, and last `Removed` if the port is gone
and its session is still closing. The session can still report `State` and
`Transmitted` while it closes.

`TxAcquire`, `TxSubmit`, `TxCancel` and `RxRelease` take the instance too. A call that names an instance other than the
one behind the device and port fails with `OS_ENOENT`, so work prepared for a
driver that has been replaced can never reach its successor. The same holds for
the instance of a session that has ended, also while the port keeps that
instance and waits for a replacement driver.

Precondition for callbacks: return promptly and never call back into either the
adapter core or `NetworkAdapterRegistry*`. Callbacks run synchronously with the
registry lock held, on the stack worker or on the thread of a caller that
removes a device, installs the hooks, starts a port or retries one (see
[Threads and locks](threading.md)). Enqueue accepted packets or completion
information into a bounded consumer queue, then perform further work outside the
callback.

`ReceivePacket` can accept a packet for later processing; that packet needs
exactly one later `NetworkAdapterRegistryRxRelease`. A frame that no consumer
takes is dropped and counted in `RxDropped`. A direct TX packet can be filled outside the
lock between `NetworkAdapterRegistryTxAcquire` and submit/cancel. The caller
must synchronize any transfer of the token to another thread.

## Current implementation limits

- `AF_LOCAL` supports stream, datagram and sequenced-packet data paths.
- `AF_INET` supports UDP datagram (`SOCK_DGRAM`) sockets in
  [internet.c](../sockets/domains/internet.c) on top of `stack/api/inet/inet.h`.
  `AF_INET` stream and other socket types, `AF_INET6`, `AF_BLUETOOTH` and
  `AF_UNSPEC` remain unsupported. `DomainCreate` in
  [domains.c](../sockets/domains/domains.c) refuses the last two.
- `getsockopt` (`SO_ERROR`, `SO_BROADCAST`) and `setsockopt` (`SO_BROADCAST`)
  are supported on `AF_INET` sockets. Other socket options and directional
  socket shutdown remain unsupported. `DESTROY` performs socket destruction.
  Local connection backlog enforcement still has a TODO in
  `HandleLocalConnectionRequest`.
- TCP and IPv6 remain unimplemented in the packet stack.
- Adapter startup asks for the checksum offloads the driver offers
  (`NetAdapterConfig_t.Features`) and configures unicast plus broadcast
  filtering. ABI 3 defines one TX checksum per frame and RX checksum results.
  Without the TX offload, `NetAdapterTxSubmit` fills a requested checksum in
  software.
  IP addressing, routing, transport protocols and wireless association are outside
  the adapter contract.
- Dedicated clients and session generations reject misrouted or stale messages;
  they do not authenticate an IPC sender or prove that DMA has stopped. The
  trusted-image limitation for live pool registration is recorded in
  [CMakeLists.txt](../CMakeLists.txt). Contract authentication requirements must
  not be mistaken for guarantees supplied by these netd checks.
