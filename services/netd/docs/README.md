# Network service architecture

netd implements local sockets and manages Ethernet adapter sessions. Socket
control uses the `sys_socket` service at `/service/net`. Adapter control and
packet descriptors use the `ctt_netadapter` contract; frame bytes travel through
registered shared-memory pools.

These documents describe the current implementation. Local sockets carry data
between processes. Internet socket creation still returns `OS_ENOTSUPPORTED`.
The packet stack worker installs the adapter hooks and answers ARP and
ICMP echo requests for the IPv4 addresses of its interfaces. An interface gets
no address by itself, since there is no DHCP client, and UDP, TCP and IPv6 are
not implemented. An adapter reaching `RUNNING` therefore does not imply working
TCP/IP sockets.

| Document | Contents |
| --- | --- |
| [Architecture](architecture.md) | Service boundaries, socket domains, execution contexts and integration points. |
| [Adapter infrastructure](adapter-infrastructure.md) | Sessions, requests, buffer layout, packet lifetimes, batching and limits. |
| [Common flows](flows.md) | Discovery, startup, TX, RX, local socket connection and data transfer. |
| [Recovery and lifecycle](recovery-and-lifecycle.md) | Retries, completion recovery, stop/restart, close, removal and diagnostics. |
| [Threads and locks](threading.md) | The threads of netd, what protects each shared object, how work crosses threads and the order of a stop. |
| [Naming](naming.md) | The words the code uses for prefixes, lifecycles, callback tables and the outbound path. |

The [IPv4 and IPv6 stack design](ip-stack-design.md) proposes the Internet stack,
worker model, asynchronous socket interface and adapter extensions. It describes
future work rather than the current implementation documented above.
The [packet core design](packet-core-design.md) specifies its first stage,
including storage, byte access, checksums, adapter integration and host tests.
The [protocol module interface](protocol-module-design.md) describes how a
protocol connects to the stack, and why it is one interface.

## Source layout

netd has three parts, and each has its own directory. [main.c](../main.c) and
[netd.yaml](../netd.yaml) hold the service initialization, the device
subscription and the discovery of adapters.

| Directory | Part |
| --- | --- |
| [adapters/](../adapters) | The driver side: the sessions with the network controller drivers, and the registry in front of them. |
| [sockets/](../sockets) | The application side: the socket RPC, the socket objects and the local domain. |
| [stack/](../stack) | The packet stack: packets, tables, protocols, the bridge to the adapter registry and the worker that runs them. |

The tables below name the files of each directory.

### adapters/session

The session core of one adapter port. It knows nothing about the registry or
about Gracht, so host tests can drive it directly.

| Source | Responsibility |
| --- | --- |
| [session.h](../adapters/session/session.h), [session.c](../adapters/session/session.c) | Transport-independent session API, lifecycle, pool sizing and control replies. |
| [session-private.h](../adapters/session/session-private.h), [lease.h](../adapters/session/lease.h) | Records of one session and the internal helpers of the session core. |
| [request-scheduler.c](../adapters/session/request-scheduler.c) | Select the next control, batch, ACK or drain request. |
| [events.c](../adapters/session/events.c) | Validate admissions, completions, drain results and progress. |
| [leases.c](../adapters/session/leases.c) | Find the lease of a packet, complete it, dispatch the final packet result and give the slot back. |
| [batches.c](../adapters/session/batches.c) | Pick the leases of the next RX or TX batch and build the batch request. |
| [tx.c](../adapters/session/tx.c), [rx.c](../adapters/session/rx.c) | Direct/copy TX and consumer RX delivery. |
| [buffers.h](../adapters/session/buffers.h), [buffers.c](../adapters/session/buffers.c) | Shared pools, slot leases and completion accounting. |

### adapters/registry

The registry holds the sessions of all ports behind one lock and talks to the
drivers.

| Source | Responsibility |
| --- | --- |
| [registry.h](../adapters/registry/registry.h), [registry.c](../adapters/registry/registry.c) | Synchronized service API, port registry, adapter instance identities and adapter worker. |
| [registry-calls.c](../adapters/registry/registry-calls.c) | Public registry calls that act on the session of one port: send, the TX and RX packet calls, snapshot, start and stop, close and retry. |
| [registry-lock.c](../adapters/registry/registry-lock.c) | The registry lock, its clock and its statistics. |
| [registry-private.h](../adapters/registry/registry-private.h) | Registry entries, the registry lock and the functions the registry files share. Lists what each registry file holds. |
| [transport.c](../adapters/registry/transport.c), [client.c](../adapters/registry/client.c) | Generated Gracht calls, reply polling and directed event handlers. |

### sockets

| Source | Responsibility |
| --- | --- |
| [manager.c](../sockets/manager.c) | Socket RPC handlers, socket registry and notification worker. |
| [socket.c](../sockets/socket.c), [socket.h](../sockets/socket.h) | Socket objects, shared send/receive pipes and cleanup. |
| [domains/domains.c](../sockets/domains/domains.c), [domains/local.c](../sockets/domains/local.c) | Domain dispatch and local socket communication. |

### stack

The directories of the stack are listed from the lowest layer to the highest.
The paths are relative to `stack/`.

| Source | Responsibility |
| --- | --- |
| [types/netaddr.h](../stack/types/netaddr.h) | IPv4 and IPv6 address values with their comparison, validity, scope and zone rules. |
| [types/ifref.h](../stack/types/ifref.h), [types/linkdefs.h](../stack/types/linkdefs.h) | Interface and binding reference values with their comparison, and the link framing, the hardware address size and the Ethernet header size. |
| [types/ipdefs.h](../stack/types/ipdefs.h) | The header sizes of IPv4 and IPv6. |
| [util/nettime.h](../stack/util/nettime.h), [util/ring.h](../stack/util/ring.h), [util/timer.h](../stack/util/timer.h), [util/scheduler.h](../stack/util/scheduler.h) | Time values, single producer queue, timer queue and bounded work scheduler. |
| [util/slot.h](../stack/util/slot.h), [util/indexlist.h](../stack/util/indexlist.h) | Shared helpers for tables of records: slot and generation references, the slot table that keeps them together with the records, the free list that the slot table is built on and that tables whose records keep their own generation use directly, and lists of record indices. |
| [util/cacheline.h](../stack/util/cacheline.h) | The size of a cache line. |
| [util/gate.h](../stack/util/gate.h) | The gate that lets a shutdown wait for the threads that are still inside an object. |
| [util/testhook.h](../stack/util/testhook.h) | The pause hooks that host tests use to stop a thread at a chosen place. They exist only when `NET_CORE_TEST_HOOKS` is defined. |
| [packet/packet.h](../stack/packet/packet.h), [packet/packet.c](../stack/packet/packet.c) | Packet descriptors: references, reading, importing, cloning and releasing. |
| [packet/context.c](../stack/packet/context.c), [packet/builder.c](../stack/packet/builder.c), [packet/metadata.c](../stack/packet/metadata.c) | The packet context, building packets, and what is known about a packet besides its bytes. |
| [packet/storage.h](../stack/packet/storage.h), [packet/storage.c](../stack/packet/storage.c) | Storage pools and the return of external storage to its backend. |
| [packet/cursor.h](../stack/packet/cursor.h), [packet/checksum.h](../stack/packet/checksum.h) | Checked reads and the Internet checksum. |
| [link/ethernet.h](../stack/link/ethernet.h), [link/ethernet.c](../stack/link/ethernet.c) | Ethernet II decoding, EtherType dispatch, and the frame builder that puts the Ethernet header and the padding around the frames that ARP and IPv4 send. |
| [tables/interface.h](../stack/tables/interface.h), [tables/route.h](../stack/tables/route.h), [tables/address.h](../stack/tables/address.h) | Logical interfaces and adapter bindings, static routes and path selection, interface addresses and source selection. |
| [output/output.h](../stack/output/output.h), [output/output.c](../stack/output/output.c) | IP output requests and the engine that keeps them through every wait. |
| [output/output-select.c](../stack/output/output-select.c), [output/output-attempt.c](../stack/output/output-attempt.c), [output/output-private.h](../stack/output/output-private.h) | Path and source selection with the path MTU, one attempt to send a request, which also commits or parks it, and the types the three output files share. |
| [output/neighbor.h](../stack/output/neighbor.h), [output/neighbor.c](../stack/output/neighbor.c) | The neighbor cache that a resolution protocol such as ARP fills: entries and their states, resolving next hops for the output engine, retries, expiry, eviction and flushing. |
| [core/module.h](../stack/core/module.h) | The interface between the stack and a protocol module: what the stack offers, and what a module offers to the stack. |
| [ipv4/arp.h](../stack/ipv4/arp.h), [ipv4/arp.c](../stack/ipv4/arp.c) | ARP for IPv4 over Ethernet: the message format, answering requests, the rules for which senders are learned, sending requests for the neighbor cache, and the IPv4 resolver of the output engine. |
| [ipv4/ipv4.h](../stack/ipv4/ipv4.h), [ipv4/ipv4.c](../stack/ipv4/ipv4.c) | IPv4 receive checks, dispatch by protocol number, and the frame builder of the output engine, which writes the IPv4 header. |
| [ipv4/icmp.h](../stack/ipv4/icmp.h), [ipv4/icmp.c](../stack/ipv4/icmp.c) | ICMP echo reply. |
| [operations/operation.h](../stack/operations/operation.h), [operations/engine.c](../stack/operations/engine.c), [operations/operation.c](../stack/operations/operation.c) | Socket operations that end later than the call that started them. engine.c holds the engine with its lock, adding it to the stack as a module (`NetOpAdd`), quiescing and the statistics. operation.c holds the limits, the lists, and submit, cancel and complete. Nothing in netd adds the engine yet. It is built so the target compiler keeps checking it until a transport adds it. |
| [operations/endpoint.c](../stack/operations/endpoint.c), [operations/passes.c](../stack/operations/passes.c), [operations/operations-private.h](../stack/operations/operations-private.h) | Endpoints, clients and resuming delivery, the passes the stack worker runs, and the records these files share. |
| [bridge/bridge.h](../stack/bridge/bridge.h), [bridge/bridge.c](../stack/bridge/bridge.c) | Bridge to the adapter hooks: creation, the hook table for the adapter registry, shutdown and statistics. |
| [bridge/ports.c](../stack/bridge/ports.c), [bridge/rx.c](../stack/bridge/rx.c), [bridge/tx.c](../stack/bridge/tx.c), [bridge/egress.c](../stack/bridge/egress.c), [bridge/tx-results.c](../stack/bridge/tx-results.c) | The port table and adapter state events, received buffers and their return, transmit records and admission, handing frames to the adapter, and transmit results. [bridge/bridge-private.h](../stack/bridge/bridge-private.h) lists what each file holds and has the records they share. |
| [core/core.h](../stack/core/core.h), [core/core.c](../stack/core/core.c) | The stack object: creation, shutdown, command submission, the services for protocol modules and the bridge that the runtime connects to the adapter registry. |
| [core/pass.c](../stack/core/pass.c), [core/ingress.c](../stack/core/ingress.c), [core/lifecycle.c](../stack/core/lifecycle.c), [core/command-handlers.c](../stack/core/command-handlers.c), [core/modules.c](../stack/core/modules.c) | The bounded pass and the order of its work sources, the receive path, the code that brings the interface table in line with adapter events, the worker commands, and the protocol modules with their timers and their own work. [core/core-private.h](../stack/core/core-private.h) lists what each file holds and has the state they share. |
| [core/command.h](../stack/core/command.h), [core/command-queue.h](../stack/core/command-queue.h) | The worker commands, and the queue that carries them to the worker. |
| [runtime/protocols.h](../stack/runtime/protocols.h), [runtime/protocols.c](../stack/runtime/protocols.c) | Which protocol modules a stack has, and their limits. |
| [runtime/runtime.h](../stack/runtime/runtime.h), [runtime/runtime.c](../stack/runtime/runtime.c) | The runtime that starts and stops the stack and its worker thread. |
| [runtime/worker.c](../stack/runtime/worker.c), [runtime/config.c](../stack/runtime/config.c), [runtime/backend.c](../stack/runtime/backend.c) | The worker loop with its clock, wait and latency reports, the fixed limits of the stack, and the bridge backend on the adapter registry. [runtime/runtime-private.h](../stack/runtime/runtime-private.h) lists what each file holds and has the state of the runtime. |

### Outside netd

| Source | Responsibility |
| --- | --- |
| [ddk/byteorder.h](../../../librt/libddk/include/ddk/byteorder.h) | Reading and writing numbers in network byte order. The header is part of the DDK, since the drivers use the same helpers. |
| [netadapter.gr](../../../protocols/contracts/netadapter.gr) | Driver contract, wire structures and replay rules. |
| [Virtio network driver](../../../modules/virtio/net/docs/README.md) | Driver architecture, contract implementation and flows back to netd. |
| [CMakeLists.txt](../CMakeLists.txt), [test targets](../../../testing/CMakeLists.txt) | Production source list and optional regression suites. |

When changing a protocol or packet lifetime, update the corresponding flow and
recovery rules here. The contract defines wire behavior; these documents explain
how netd implements and uses it.

## Include rules

A directory includes headers from its own directory and from the directories
its row names, never from any other. The directories of the stack form layers,
and a layer never includes a layer above it. The stack rows leave out the
`stack/` prefix.

| Directory | May include from |
| --- | --- |
| `types`, `util` | Nothing else in netd. |
| `packet` | `types`, `util` |
| `link` | `types`, `util`, `packet` |
| `tables` | `types`, `util`, `packet` |
| `output` | `types`, `util`, `packet`, `tables` |
| `core/module.h` | `types`, `util`, `packet`, `link`, `tables`, `output` |
| `ipv4` | `types`, `util`, `packet`, `link`, `tables`, `output`, `core/module.h` |
| `operations` | `types`, `util`, `packet`, `tables`, `core/module.h` |
| `bridge` | `types`, `util`, `packet`, `tables`, and `adapters/registry`. |
| `core` | `types`, `util`, `packet`, `link`, `tables`, `output`, `core/module.h`, `bridge` |
| `runtime` | Every stack directory above except `operations`, and `adapters/registry`. |
| `sockets` | Nothing else in netd. |
| `adapters/session` | Nothing else in netd. |
| `adapters/registry` | `adapters/session` |
| `main.c` | `adapters/registry`, `stack/runtime`, `sockets` |

`tables` holds only the interface, address and route tables. `output` holds the
IP output engine and the neighbor cache, which both build on those tables.

`core/module.h` is the interface between the stack and a protocol module. It is
one header with a rule of its own, so that `ipv4` and `operations` can include
it without including the rest of `core`.

`core` holds the stack object. It does not name a protocol and reaches the
adapter registry only through the bridge. `runtime` is the one directory that
names the protocol modules in `ipv4` and calls the registry.

The stack in `core` does not know the socket operation engine. The engine is a
protocol module, and whoever needs it adds it through the module services.

The `types` directory holds the plain values that several layers carry:
interface and binding references, address values, the link framing and the
hardware address size. This is how a packet carries the binding it arrived on
without the packet code seeing the interface table.

The session core in `adapters/session` does not know the registry, and the
registry does not know the stack. Only the bridge and the runtime include the
registry.

The socket manager in `sockets` shares no code with the stack yet. It
includes no header from the other directories, and only `main.c` includes one
of its headers.

`testing/net/core_test.py` checks these rules before it builds the tests. It
also fails on an include that names a directory and finds no file there.
