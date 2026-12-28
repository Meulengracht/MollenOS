# IPv4 and IPv6 stack design

Status: proposed architecture. Scope: a Vali implementation for balanced desktop
and server networking, with TCP, UDP, POSIX sockets and a native asynchronous API.
This describes work to implement, except where a section identifies existing code.

Build the protocol stack inside netd. Each network worker processes a connection's
packets, application requests and timers in one serialized context. Applications
and controller drivers communicate with netd through shared buffers and bounded
queues. The kernel supplies isolation, memory and DMA access control, scheduling,
interrupt delivery and notifications.

The throughput target is to amortize process crossings over batches, keep active
connection state on one worker, and reuse registered memory. Measure the resulting
costs on Vali before selecting queue sizes or making line-rate guarantees. A
microkernel makes these service boundaries possible, but their cost still depends
on IPC, scheduling, cache traffic and the driver.

## Existing integration points

| Existing code | Consequence for the design |
| --- | --- |
| [Internet domain](../sockets/domains/internet.c) implements `AF_INET` UDP datagram sockets on `stack/inet/inet.h`. | `AF_INET` `SOCK_DGRAM` sockets use the stack worker directly for send and receive pipes, with deferred Gracht replies for bind and connect plus `SO_ERROR` and `SO_BROADCAST` options. Keep the local domain unchanged while adding TCP, IPv6, and native async socket queues later. |
| [Service startup](../main.c) installs the hooks of the stack. | The runtime supplies the ingress bridge and connects ARP, IPv4 receive checks, ICMP echo and destination unreachable (`ipv4/`), UDP over IPv4 (`udp/`), TCP over IPv4 (`tcp/`), the Internet socket layer (`inet/`) and the DHCPv4 client (`dhcp/`), which configures Ethernet interfaces with IPv4 addresses and routes at runtime. TCP has no sockets yet and only answers segments that reach no connection with a reset. TCP sockets, IPv6, native async socket queues and multi-worker scaling remain future work. |
| [Adapter hooks](../adapters/registry/registry.h) execute inside a call of the registry, on the stack worker. | Hooks enqueue bounded work and return. Protocol processing and packet release happen outside the hook. |
| [Adapter registry](../adapters/registry/registry.c) belongs to the one stack worker and has no lock. | More workers need a split of the registry first, as a separate scaling change. |
| [Socket manager](../sockets/manager.c) holds `g_socketExecution` across socket operations. | Route Internet operations to workers with a safe object-lifetime handoff. Adding threads behind this mutex will not remove serialization. |
| [Adapter contract](../../../protocols/contracts/netadapter.gr) supports queue zero, one frame segment and two checksum offloads: one TX checksum per frame (start and offset) and RX checksum results (verified, or the sum of the frame after its Ethernet header). | TCP and UDP ask for it with `NetFrameSetChecksum` while they write their segment into the frame, and the bridge passes the request on in `NetAdapterTxPacket_t.Checksum`. netd fills it in software when the driver has no offload, so the transports need no second path. Received packets carry the adapter's result in `NetPacketMetadata_t.ReceiveChecksum`, and `NetChecksumInitFromReceive` turns a complete sum into the sum of one segment. Multi-queue and scatter/gather require a negotiated extension. |
| [Adapter defaults](../adapters/session/session.h) request 32 TX and 128 RX slots, with up to 96 RX pool packets held by consumers and 16 copy slots. A quarter of the RX slots always stays with the driver. | These are startup bounds, not capacities for a TCP receive window or a high-rate server. |
| [Socket protocol](../../../protocols/net.gr) returns socket grants and SHM transfers. | Extend the current grant-based setup. Do not introduce raw global object IDs as authority. |
| [Runtime worker creation](../../../librt/libos/uthreads/xunit.c) leaves affinity setup as a TODO. | Worker serialization can ship first. Verified CPU placement is a dependency of per-core tuning. |

The working tree already uses SHM transfers for adapter pools. Some older network
documentation and the CMake warning still describe pre-migration restrictions.
Use the actual grant and DMA implementations when checking access guarantees.
In particular, [grant token creation](../../../kernel/handles/grants.c) still has
a fixed-secret TODO. Production isolation requires that issue to be resolved.

## Processes and execution

```mermaid
flowchart TB
    APP[Application]
    POSIX[POSIX socket runtime]
    ASYNC[Native asynchronous runtime]
    APP --> POSIX
    APP --> ASYNC
    POSIX --> AQ[Application submission and completion queues]
    ASYNC --> AQ
    subgraph NETD[netd process]
        CTRL[Socket setup and network configuration]
        W0[Worker 0: IP, UDP, TCP, timers]
        W1[Worker 1: IP, UDP, TCP, timers]
        A0[Adapter queue 0]
        A1[Adapter queue 1]
        CTRL --> W0
        CTRL --> W1
        W0 <--> A0
        W1 <--> A1
    end
    AQ <--> W0
    AQ <--> W1
    A0 <-->|Shared frame buffers and descriptors| DRIVER[NIC driver process]
    A1 <-->|Shared frame buffers and descriptors| DRIVER
    DRIVER <--> NIC[NIC queues]
    KERNEL[Kernel: grants, DMA, scheduling, events] -.-> NETD
    KERNEL -.-> DRIVER
```

The diagram shows the eventual multi-queue arrangement. ABI 2 initially supplies
one adapter queue through the existing adapter worker.

Keep Ethernet parsing, IP, UDP and TCP as modules in the same address space. A
worker calls those modules directly while processing a packet. Separate services
remain appropriate for DNS resolution, configuration policy and applications such
as TLS or QUIC endpoints. They need not participate in every TCP packet.

One worker is the only writer of each connection's mutable state. It runs a
bounded event loop covering receive packets, socket submissions, transmit results,
expired timers and control messages. Protocol handlers never wait for a peer,
another worker, an RPC reply or free transmit storage. They record the next state
and return. Cooperative tasks can serve management work, but a task per packet
would add allocation and scheduling costs to the main path.

Start with one stack worker using the same interfaces intended for several.
Add workers when measurements justify them, up to the useful CPU and NIC queue
count. Give each worker its own packet metadata cache, connection table and timer
queue. Keep workers as separately scheduled threads, with explicit affinity once
the runtime supports it. Small systems can use one worker and sleep when idle.

For established traffic, classify the address family, protocol, local and remote
addresses, ports and applicable interface scope into a stable worker assignment.
An incoming TCP connection stays on the worker selected for its SYN. Outgoing
sockets keep their assigned worker, with a lookup or steering entry for return
traffic. A single UDP socket also has one worker unless the application explicitly
creates a group of sockets for distribution. That preserves receive ordering and
avoids concurrent changes to socket state.

RSS, when available, should send matching traffic to the assigned worker. A
software handoff remains necessary for mismatches, multicast and NICs with one
receive queue. Hardware hashes are hints. Validate the packet before using its
fields. Route fragments to a stable reassembly worker using the IP reassembly
identity and interface scope, then classify the assembled datagram for transport.
Noninitial fragments have no usable transport ports.

Binding and listener registration need a serialized registry for port conflicts,
wildcard addresses and reuse rules. Publish lookup snapshots to workers. Accepted
connections are delivered to pending accept requests through bounded messages.
Configuration changes publish versioned route and address snapshots, and workers
acknowledge replacement before the old snapshots are freed. Existing flows stay
on their workers when the worker count changes. Live migration can wait.

Each interface has one ARP/ND state writer. Workers cache completed next-hop
results with a version. A miss sends a resolution request to that writer and
parks the operation within a byte and packet budget. Resolved traffic does not
visit a central neighbor service on every send.

## Packet storage and buffer lifetime

The [packet core design](packet-core-design.md) specifies the storage model, local
APIs, adapter handoff and tests for the first implementation stage.

Use a common `NetPacket_t` representation for IPv4 and IPv6. It contains a bounded
list of buffer slices, validated layer offsets, total length, interface identity,
address-family metadata and checksum status. A slice identifies storage by local
buffer ID, generation, offset and length. Wire descriptors never contain process
pointers. Parse headers through checked byte accessors so unaligned Ethernet
headers work on all supported architectures.

Keep protocol metadata separate from payload storage. Protocol handlers advance
offsets without moving the payload. Generate headers in stack-controlled headroom
or a small header buffer. The initial ABI 2 output path linearizes the frame when
required. A later scatter/gather path can submit headers and payload separately.

Wrap an accepted `NetAdapterRxPacket_t` exactly once. Its current API is not
reference counted. Any internal packet references must converge on one final
`NetworkAdapterRegistryRxRelease` outside the hook, after all users have
finished. If the ingress queue is full, decline the packet immediately and
account for the drop. A hook may not block or call back into adapter operations.

Separate NIC buffers from storage needed for long protocol waits. TCP receive
reordering, application receive queues and IP reassembly must not occupy the last
posted NIC buffers. Use bounded stack storage for those cases and return the
adapter packet promptly. A UDP worker can parse and deliver a datagram within
one pass. An application that pauses must not prevent NIC buffer replenishment.

The application receive path initially copies validated payload into a private
client buffer pool. This gives native applications direct access to their receive
storage without mapping other clients' packets. POSIX `recv` copies those bytes
to the caller's supplied memory. Sharing the entire NIC receive pool with every
application would expose unrelated traffic, including bytes arriving after a slot
is reused. Slot numbers alone cannot enforce page-level memory permissions.

Zero-copy application receive is a later, explicit mode. It requires pages or
pools isolated to the recipient, safe clearing and reuse, and a steering or
mapping design that preserves that isolation. A return deadline can stop further
admission or disconnect the client. Recycling its pages for another client still
requires proof that the old mappings and device accesses can no longer reach them.
NIC DMA into an arbitrary posted application buffer is not a general solution:
the destination socket is usually known only after inspecting the packet.

### Send completion has several meanings

| Event | Meaning | Buffer consequence |
| --- | --- | --- |
| Operation admitted | netd reserved the resources required to process the request. | Shared input may still be read. |
| Send completed | netd accepted the reported byte count into its send state. | Copied input can be reused. A loaned range remains in use until a separate release. |
| Driver TX completed | The device has finished accessing this frame. | Its adapter slot can be recycled after the adapter protocol's checks. TCP payload may still be needed. |
| TCP bytes cumulatively acknowledged | The remote TCP accepted every byte through the acknowledgment point. | Retransmission storage below that point can be released once local users and device accesses finish. |
| Buffer released | netd and the driver will no longer access the application range. | The application may modify or reuse it. |

TCP acknowledgment does not establish that the remote application consumed the
bytes. UDP provides no transport delivery acknowledgment. Neither a timeout nor
loss of a driver connection establishes that DMA has stopped.

SACK alone does not release retransmission bytes. A receiver may discard data
that it selectively acknowledged, so the sender keeps those bytes until a
cumulative acknowledgment arrives. See [RFC 2018](https://www.rfc-editor.org/rfc/rfc2018.html).

The first TCP implementation copies accepted application bytes into bounded
retransmission storage. It then builds adapter frames from that storage. This
decouples TCP's round-trip lifetime from the small hardware pool, at the cost of
copying during frame construction. UDP can copy input directly into a TX frame
when neighbor resolution and adapter capacity are ready.

Later, registered application TX buffers can remain stable until their release
completion, with TCP retransmission referring to the same immutable bytes. That
mode needs a proven access-control contract for aliases and writes while a range
is in use. Copying remains the fallback for ordinary writable buffers, small
sends, devices requiring bounce buffers and unsupported segment layouts.

Copy counts must be reported by path. Shared memory removes payload serialization
from IPC, but the current [GENET transfer code](../../../modules/eth/genet/transfer.c)
copies between shared frames and private DMA storage. A shared pool by itself
does not establish end-to-end zero-copy operation.

## Application protocol and POSIX compatibility

Keep Gracht RPC for socket creation, binding, options, pool registration, queue
setup and configuration queries. Introduce a versioned Internet data interface
with shared submission and completion rings. Existing `sys_socket` method numbers
and local socket layouts remain stable. New methods or a separate negotiated
contract describe the new layout explicitly.

A client opens queue pairs for the workers hosting its sockets. Several sockets
can share a queue pair. For a multithreaded client, the runtime either serializes
submission locally or allocates separate pairs. Each shared ring has one producer
and one consumer. A duplicated socket reference remains attached to the same
connection worker, including when another process imports it.

Preserve operation order for a socket within one submission queue. Concurrent
submissions through different queues are serialized by the connection worker,
with no implied ordering between the submitting threads. Define how partially
completed sends and cancellation interact with that order before freezing the ABI.

The descriptor format must specify fixed-width fields, byte order, alignment and
version before implementation. Its logical contents are request ID, socket
reference, operation, buffer ID and generation, offset/length or bounded vector,
flags, deadline and application cookie. Addresses and ancillary data are copied
into validated private metadata at admission. Snapshot descriptors once, check
all ranges against the registered view and use the snapshot for the operation.

Support asynchronous connect, accept, send, receive, shutdown and cancellation.
An accepted request produces exactly one terminal operation result with its byte
count and error. Initial receive requests are single-shot. A future multishot
mode needs explicit per-result credits and a separate terminal marker.

TCP sends may complete partially. UDP sends preserve a whole datagram or fail.
TCP receives return available ordered bytes, while datagram receives preserve
message boundaries and report truncation. Pending receives use registered output
ranges, and EOF is a successful zero-byte stream receive after buffered data has
been delivered. Asynchronous network errors have a bounded error queue and a
defined overflow indication.

`Cancel` has its own result describing whether it took effect. The original
request still produces one terminal result, even when cancellation races with
completion. Cancelling a send cannot withdraw bytes already accepted into TCP or
sent to the network. A cancelled operation releases application buffers only
after actual access has stopped. Shutdown-write sequences FIN after accepted
bytes, and shutdown-read has a defined discard policy. Socket destruction is
separate from both.

The Internet socket layer of today has no Cancel call. A socket holds one bind,
connect or listen at a time, and only a close drops it. The record and the pipes
stay until nothing in the stack uses them, and `Released` reports that. (Until
2026-12-23 an operation engine had a Cancel. See section 3 of
[inet-sockets-design.md](inet-sockets-design.md).) A packet that was handed to
IP output cannot be cancelled either. A socket may close while its packets are
under way. They still leave, and their results are recognized as old.

IP output is one call, `NetOutputSend`
([output.h](../stack/routing/output/output.h)). It chooses the source and path,
looks up the link address, and writes the frame straight into an adapter slot.
The transport writes its segment into that frame with the chosen source in the
checksum. If the link address is still being asked for, the finished frame waits
in a packet block on the neighbor entry, at most 4 per neighbor. Output keeps no
record of a packet. A connected transport pins its source address. A limited
broadcast that names its interface can require 0.0.0.0 instead
(`UnspecifiedSource`), which the DHCP client uses while it checks an old address.
The path MTU function receives that source and the selected path, and the IP
attributes travel with the packet. (Until 2026-12-23 output kept a request for
each packet, which could wait, choose again and be cancelled.)

Use a client-session generation and nonwrapping request IDs to reject stale
submissions and completions. Do not replay a send into a new netd session after a
restart. Reusing the current adapter admission journal for application requests
would mix two different lifetimes.

Reserve completion storage before admitting an operation. Include any promised
buffer-release result in that reservation. If a client stops draining results,
stop accepting its work while other clients and adapter completions continue.
Ring overflow may terminate that client's session, but it cannot silently discard
a result that determines whether memory is safe to reuse.

Keep cancellation and close progress available through reserved control capacity.
An abandoned receive request must not consume the last credit needed to cancel
it. Shutdown and cancellation also need bounded completion storage.

The producer writes descriptors before publishing its index with release
ordering. The consumer observes the index with acquire ordering. Separate the
producer and consumer counters onto different cache lines. Specify wrap-safe
index arithmetic and capacity limits, including the atomics available on i386.
Validate client-controlled counters against private progress before indexing.
CPU memory ordering does not replace DMA cache synchronization.

Notifications indicate possible work. The ring state is authoritative. Before
sleeping, publish interest in notification and recheck queue progress through a
defined atomic or kernel wait protocol. Producers signal after publishing work
when a waiter may sleep. Test the empty-to-nonempty race and failed notification
recovery. An unconditional syscall per descriptor would defeat batching.

POSIX calls use the same Internet socket state machines. Blocking calls wait in
the application runtime, leaving netd workers runnable. Nonblocking connect
reports progress and completes through writability plus `SO_ERROR`. Readiness is
derived from receive data, EOF, errors and send credits. Preserve `poll`/I/O-set
semantics, partial stream transfers, `MSG_PEEK`, datagram truncation, `TCP_NODELAY`,
timeouts, socket inheritance and shared-reference behavior. The existing local
domain keeps its own pipe path during this work.

Moving validation off `g_socketExecution` requires an explicit lifetime change.
`OSHandleValidate` currently does not keep the service object alive. A queued
operation must hold an operation reference established while cleanup is excluded,
and the worker must drain or cancel such references before destroying its socket.
Validation followed by unlocking and saving a raw pointer is insufficient.

## IPv4 and IPv6 protocol scope

Implement a host stack first. Include loopback, multiple interfaces, route lookup,
source-address selection and configurable interface policy. Forwarding, NAT,
bridging, tunnels and IPsec are separate projects. Reserve policy hooks at
validated ingress, socket admission and egress without adding per-layer IPC.

| Area | Initial usable host implementation |
| --- | --- |
| Ethernet and interfaces | Frame validation, MTU, unicast/broadcast and required multicast reception. Loopback bypasses hardware while using the same IP and transport logic. It does not exist yet, so output selection refuses 127.0.0.0/8 and `::1` with `OS_ENETUNREACH`, as a destination and as a source, and no such packet reaches the default route. |
| IPv4 | Header length and checksum validation, local delivery, bounded option parsing, route lookup, TTL handling, fragmentation/reassembly and ICMP errors/echo. ARP resolution includes retries, expiry and address-conflict handling. A learned address stays in use after its reachable time of 60 seconds. The next packet that uses it starts a check, which asks the known link address directly while packets keep going there. An address that no packet uses is forgotten ten minutes later. Use the host behavior in [RFC 1122](https://www.rfc-editor.org/rfc/rfc1122.html) with its applicable updates. |
| IPv6 packets | Header and extension-chain validation, scoped addresses, fragmentation/reassembly and ICMPv6. Enforce minimum-link-MTU rules and packet-size behavior from [RFC 8200](https://www.rfc-editor.org/rfc/rfc8200.html). |
| IPv6 neighbors | Router solicitation/advertisement, neighbor solicitation/advertisement, neighbor reachability, redirects with validation and router lifetimes. Implement [RFC 4861](https://www.rfc-editor.org/rfc/rfc4861.html). |
| IPv6 addresses | Link-local configuration, DAD, SLAAC, preferred/valid lifetimes and deprecation follow [RFC 4862](https://www.rfc-editor.org/rfc/rfc4862.html). Multiple addresses per interface are normal. |
| Address and route choice | Carry IPv6 zone/interface scope through sockets, routes and caches. Use [RFC 6724](https://www.rfc-editor.org/rfc/rfc6724.html) as the address-selection baseline and track its applicable updates. |
| Multicast | IPv6 group membership and MLDv2 are part of usable IPv6. [RFC 9777](https://www.rfc-editor.org/rfc/rfc9777.html) supersedes RFC 3810. Add IPv4 multicast membership with the corresponding IGMP implementation. |
| UDP | IPv4 and IPv6, connected/unconnected sockets, checksums, multicast/broadcast policy, packet metadata, truncation and ICMP error association. Enable UDP checksums on send. IPv6 uses the normal mandatory-checksum rules. |
| Configuration | Static configuration first. Add DHCPv4 and SLAAC, router-advertised DNS, then DHCPv6 client support using [RFC 9915](https://datatracker.ietf.org/doc/html/rfc9915), which supersedes RFC 8415. DNS query/cache policy stays outside the packet worker. |

Use [RFC 8504](https://www.rfc-editor.org/rfc/rfc8504.html) as an IPv6 host
requirements checklist, together with published updates to the protocols it
references. Record each requirement against an implementation and test. Early
static-address milestones are development subsets, not complete IPv6 support.

Multicast reception is an immediate driver dependency. Startup currently requests
unicast and broadcast only, and Virtio advertises no optional adapter features.
IPv6 neighbor discovery needs multicast even for ordinary unicast connections.
Implement and negotiate `ALL_MULTICAST` where supported, filtering groups inside
netd initially. Add exact multicast filters and live membership updates later.
If a device cannot receive required groups, report that IPv6 is unavailable on
that interface rather than presenting a working address with broken discovery.

Bounds apply to extension-header bytes, option count, fragment count, reassembly
bytes, active datagrams and processing time. Reassembly keys include interface
scope where required. Reject IPv6 overlaps and handle atomic fragments according
to the specification. Use a documented conservative overlap policy for IPv4.
Keep required error responses and protocol timeouts separate from resource-limit
drops, with counters for both. An extension-header budget must still admit the
headers needed by the supported host protocols, including MLD.

Maintain path MTU state independently of interface MTU. Validate ICMP quotations
against recent traffic before applying errors or reducing a path limit. Support
ICMP-based discovery plus transport probing and black-hole recovery. UDP can
report MTU changes and errors, but generic UDP cannot invent peer acknowledgments
for probe detection. A UDP application or transport can supply that feedback for
[DPLPMTUD](https://www.rfc-editor.org/rfc/rfc8899.html).

### TCP implementation

Implement one TCP engine over a family-independent IP send interface. IPv4 and
IPv6 supply their address types, pseudo-header checksum and packet-size limits.
The connection table, stream sequencing, timers and socket behavior are shared.

Use [RFC 9293](https://www.rfc-editor.org/rfc/rfc9293.html) for connection state,
sequence validation, opening/closing, resets and stream semantics. The usable
baseline includes congestion control, retransmission, out-of-order receive,
delayed ACKs, zero-window probes, half-close and TIME-WAIT. Keep the retransmission
timer consistent with [RFC 6298](https://www.rfc-editor.org/rfc/rfc6298.html).

Start with a tested Reno/NewReno implementation, window scaling, timestamps and
SACK. Add [CUBIC](https://www.rfc-editor.org/rfc/rfc9438.html) and pacing before
calling the stack a high-throughput implementation. Keep congestion control
separate from loss detection so [RACK-TLP](https://www.rfc-editor.org/rfc/rfc8985.html)
can follow without replacing the connection state machine. ECN support belongs
in the general-purpose host plan.

Budget SYN state, established connections, out-of-order bytes and TIME-WAIT
entries separately. Use unpredictable initial sequence numbers and ephemeral
ports from a suitable system random source. SYN cookies are an overload measure
with explicit option limitations. Rate-limit challenge responses and invalid
traffic without logging every packet.

A receive window reflects bytes netd can store even if the application pauses.
Once cumulatively acknowledged, data must survive until application consumption
or connection termination. Apply send credits to retransmission bytes as well as
queued TX descriptors. Memory tuning therefore follows connection count and
bandwidth-delay product, rather than the number of NIC ring entries.

For example, sustaining 1 Gbit/s over a 50 ms round trip requires about 6.25 MB
in flight before protocol overhead. This is a sizing example, not a measured Vali
result. Socket autotuning can grow within per-client and global limits, while
idle connections keep small allocations.

## Adapter scaling and scheduling

Keep ABI 2 as the correctness path. Add a negotiated contract version with
independent queue pairs, per-queue pools or pool partitions, scatter/gather and
explicit offload metadata. Packet checksums, VLAN handling, segmentation and RSS
each need separate capability bits and software fallbacks. A received checksum
status must distinguish verified, unverified and invalid, including its scope.

ABI 2 has session-wide batch and completion sequences. Multiple workers cannot
advance them independently. The new version should define per-queue publication,
admission and completion sequences, with a port coordinator for configuration,
stop and close. A stop result must cover every queue before shared pools can be
released. Keep the current replay and lost-completion tests as contract tests.

Offer shared descriptor rings between netd and the driver after measuring the
Gracht batch path. Setup and lifecycle still use RPC. Rings become the durable
source of submission/results until acknowledged, while IPC events act as
notifications. Specify publication, deduplication, credit return, restart and
stop barriers as part of that transport. Sending the same packet through both
ring and message paths would risk duplicate transmission.

Only the driver handles MMIO, device descriptors and DMA synchronization. Reuse
registered mappings and batch access transitions where the existing DMA API
permits it. CPU acquire/release ordering cannot substitute for cache maintenance
on noncoherent ARM devices. Queue-specific packet storage must respect cache-line
and DMA-region granularity to prevent unrelated packets sharing an unsafe access
transition.

Flush pending work promptly at low load. Under sustained load, process batches
up to packet and time budgets, then service timers and other runnable clients.
Take the negotiated adapter batch limit into account. For initial experiments,
use an internal batch limit of 32 and a worker pass budget of 50 microseconds,
then tune both against latency and CPU measurements. These are proposed starting
values, not protocol limits. Never wait to fill a batch before sending a lone
packet or a required TCP ACK.

Use interrupts while idle and bounded polling while busy. Always-on busy polling
is an opt-in server setting because it consumes an otherwise idle core. The
budgeted interrupt/polling approach has a reference in
[NAPI](https://docs.kernel.org/networking/napi.html). Shared buffer rings with
explicit fill/completion accounting have a reference in
[AF_XDP](https://docs.kernel.org/networking/af_xdp.html). These are design
references, not implementation dependencies.

A worker timer queue tracks absolute monotonic deadlines. Start with a heap and
measure its cost before introducing a timing wheel. Sleep until work or the next
deadline, with a race-free wake protocol. Fine-grained TCP pacing may require
runtime timer improvements, and must not depend on when the adapter worker
wakes. That worker sleeps until the next deadline of a port.

Use per-flow egress queues with deficit round-robin byte accounting. Reserve
bounded progress for ARP/ND, TCP ACKs and teardown, while rate-limiting this control
traffic so a flood cannot monopolize the worker. UDP quotas and pacing govern
local resources. Applications still need congestion control appropriate to their
protocol, as described in [RFC 8085](https://www.rfc-editor.org/rfc/rfc8085.html).

## Resource limits and failure handling

Every queued operation has a resource charge. Track bytes and entries per socket,
client, worker and interface. Bound unresolved-neighbor traffic, fragment state,
TCP retransmission and reordering, receive queues, pending accepts, registered
memory and completion records. Use shared global limits with worker-local credits
to keep ordinary admission off a global lock.

| Condition | Required response |
| --- | --- |
| Sender exhausts its quota | Stop admission or complete with a defined resource error. POSIX blocking waits occur in the client. |
| TCP receiver runs out of planned storage | Reduce the advertised window without discarding already acknowledged data. |
| UDP receiver is slow | Drop whole datagrams with per-socket/interface counters. Other sockets continue. |
| Neighbor resolution fails | Finish dependent operations or report asynchronous errors according to their acceptance state. Release all parked resources. |
| Client exits | Cancel its requests and close its references. Keep any buffers still in actual device use until completion or proven device stop. |
| Link goes down | Publish interface state, invalidate affected neighbor state and apply bounded connection retry policy. A carrier change alone need not destroy every TCP connection. |
| Driver restarts or disappears | End the old session, reject stale results and quarantine ambiguous DMA storage until the device framework proves access stopped. Rebuild pools under a new generation. |
| netd restarts | Existing sockets fail visibly. Applications reconnect through a new session. Configuration can be restored, but live TCP continuity needs a separate replication design. |

For a driver failure, netd may keep TCP state only if its retransmission bytes are
still valid and safely accessible. Recovery must preserve the local addresses
and connection tuple, respect transport timeouts and avoid resubmitting storage
that an old device may still access. The design does not promise transparent
connection survival across driver or netd restarts.

Fast queue setup requires authenticated peer identity and least-privilege grants
for rings and data views. Check imported socket authority before binding it to a
worker queue. Capture safe operation references before admitting work. Restrict
raw packet access, interface configuration and source-address spoofing separately
from ordinary TCP/UDP sockets. Descriptor validation must remain effective when
a client changes shared metadata concurrently.

Collect per-worker counters and aggregate them outside packet processing. Include
packets and bytes, batch sizes, drops by reason, copies by path, queue high-water
marks, notification failures, timer lateness, IPC calls, TCP retransmissions and
memory use. Error logs identify the interface, session/queue and operation when
relevant. Use sampling or rate limits for malformed traffic and repeated faults.

## Implementation stages and acceptance

| Stage | Change | Evidence required before moving on |
| --- | --- | --- |
| 1. Packet core | Checked packet slices, checksums, interface/route model, worker loop, timers and adapter-hook bridge. Single worker using ABI 2. | Host tests run production packet code with a fake clock and adapter. No hook re-entry, leaked RX packets or unbounded queue growth. |
| 2. Static dual-stack UDP | ARP, IPv4/ICMP, IPv6/ICMPv6, ND, static addresses, multicast reception, loopback and UDP. Define the native queue ABI and POSIX bridge in this stage. | IPv4/IPv6 echo and UDP interoperability. Neighbor expiry, cancellation, bad frames, completion saturation and address scope pass. |
| 3. General host behavior | Reassembly, PMTU handling, SLAAC/DAD, MLD, configuration clients and socket options. | Fragment/extension fuzzing, duplicate addresses, route changes, multicast-snooping networks and MTU black holes pass. Track remaining RFC requirements explicitly. |
| 4. TCP baseline | State machine, bounded stream storage, congestion control, retransmission, window scaling, SACK and POSIX semantics. | Real-peer interoperability under loss, duplication, reordering, partial writes, half-close and zero-window conditions. Validate restart and buffer lifetimes. |
| 5. Parallel workers | Remove global locks from Internet packet processing, implement CPU placement and multi-queue adapter contract. | Throughput scales across independent flows. Fairness and tail latency hold with mixed traffic. Stale-queue and multi-queue stop tests pass. |
| 6. Copy and IPC reduction | Scatter/gather, supported offloads, descriptor-ring driver transport and optional application buffer loans. Add CUBIC/pacing and RACK-TLP as tested increments. | Per-path copy and IPC counts fall without lifetime regressions. Compare throughput, CPU cost and p99 latency to the ABI 2 path. |

Place dedicated tests under `testing/`, including a proposed `testing/net/`
directory for packet fixtures, deterministic protocol tests, fuzz targets and
interoperability runners. Keep OS calls behind small interfaces so host tests
exercise the production parser and state-machine code. Inject timer events,
allocation failures, exhausted credits and reordered/lost IPC events. Check
invariants after each step, including exactly one final packet release and one
terminal operation result.

Run interoperability tests against independent TCP/IP implementations. A Linux
peer can supply delay, loss, duplication and reordering, while packet captures
verify the actual wire behavior. Cover IPv4 and IPv6 equally, both native and
POSIX clients, and mixed workloads where short interactive flows share a link
with bulk transfers. QUIC applications are a useful later test of UDP batching,
packet metadata, pacing and error delivery without adding QUIC to netd.

Performance reports record hardware, driver, MTU, offloads, worker count and CPU
placement. Measure throughput, packets per second, cycles per packet, p50/p99
latency, wakeups, IPC rate, memory per connection and idle CPU use. Include tiny
UDP datagrams, MTU-sized traffic, bulk TCP over several RTTs, connection churn and
slow receivers. Report single-flow and many-flow results separately. A single
connection remaining on one worker is an intentional scaling limit.

Use QEMU for functional AMD64, generic AArch64 and RPi4b boots as changes land,
and real hardware for throughput conclusions. Record kernel boot checkpoints
separately from full network-service reachability. Follow the repository's
[build instructions](../../../BUILDING.md) and existing network regression suites.
When new runners or build options are introduced, document their exact commands
there. The first implementation change should deliver stage 1 with tests before
adding wire-visible IPv4 or IPv6 behavior.
