# Network service architecture

netd implements local sockets and manages Ethernet adapter sessions. Socket
control uses the `sys_socket` service at `/service/net`. The read-only
`sys_netconfig` service at the same path shows how each interface is
configured, and the `ifconfig` tool prints it. Adapter control and
packet descriptors use the `ctt_netadapter` contract; frame bytes travel through
shared-memory pools.

These documents describe the current implementation. Local sockets carry data
between processes. The packet stack installs the adapter hooks and
answers ARP and ICMP echo requests for the IPv4 addresses of its interfaces.
AF_INET datagram sockets carry UDP over IPv4: the Internet socket layer of the
stack reads and writes the shared pipes of a socket, and the socket manager
opens, binds, connects and closes the socket through it. Other Internet
socket types are refused. The DHCP client of the stack gives every Ethernet
interface its IPv4 address and routes. The TCP module only answers segments
that reach no connection with a reset. Stream sockets over IP come in a later
stage, and IPv6 is not implemented. An adapter reaching `RUNNING` therefore
does not imply working TCP/IP sockets.

| Document | Contents |
| --- | --- |
| [Architecture](architecture.md) | Service boundaries, socket domains, execution contexts and integration points. |
| [Adapter infrastructure](adapters.md) | Sessions, requests, buffer layout, packet lifetimes, batching and limits. |
| [Common flows](flows.md) | Discovery, startup, TX, RX, local socket connection and data transfer. |
| [Recovery and lifecycle](recovery-and-lifecycle.md) | Retries, completion recovery, stop/restart, close, removal and diagnostics. |
| [Threads and locks](threading.md) | The threads of netd, what protects each shared object, how work crosses threads and the order of a stop. |
| [Naming](naming.md) | The words the code uses for prefixes, lifecycles, callback tables and the outbound path. |

The [IPv4 and IPv6 stack design](ip-stack.md) proposes the Internet stack,
worker model, asynchronous socket interface and adapter extensions. It describes
future work rather than the current implementation documented above.
The [packet core design](packet-core-design.md) specifies its first stage,
including storage, byte access, checksums, adapter integration and host tests.
The [protocol module interface](protocol-module-design.md) describes how a
protocol connects to the stack, and why it is one interface.
The [direct transmit build design](tx-direct-build-design.md) describes how
frames are written straight into the adapter slot and why slots are no longer
cleared. It is implemented. The [Internet sockets design](inet-sockets-design.md)
describes how the stack worker reads and writes the pipes of Internet sockets,
and how bind, connect and close reach it. The [DHCPv4 client design](dhcp-client-design.md)
describes how an interface gets its address and routes at runtime, and the
limited broadcast support of the stack that the client needs. The
[interface configuration design](configuration-design.md) moves the client
out of the stack, on top of a narrow control interface, and groups the stack
directories into layers. The
[SO_BROADCAST note](broadcast-design.md) describes how the stack tells
broadcasts, the limited one and the directed broadcast of a subnet, from
unicast, and when it sends and accepts them. The [TCP design](tcp-design.md)
describes TCP for stream sockets, with the two pipes of a socket as its send
and receive buffers. It was approved on 2026-12-21 and is built in stages.
The note names the stages that are done.

## Source layout

netd has three parts, and each has its own directory. [main.c](../main.c) and
[netd.yaml](../netd.yaml) hold the service initialization, the device
subscription and the discovery of adapters. [netconfig.c](../netconfig.c) next
to them answers the requests of [netconfig.gr](../../../protocols/netconfig.gr):
it asks the runtime for one interface and converts it to the contract.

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

The registry holds the sessions of all ports and talks to the drivers. Only the
stack worker calls it, so it has no lock.

| Source | Responsibility |
| --- | --- |
| [registry.h](../adapters/registry/registry.h), [registry.c](../adapters/registry/registry.c) | Service API, port registry, adapter instance identities, the messages of the drivers and the visits of the ports after a pass. |
| [registry-calls.c](../adapters/registry/registry-calls.c) | Public registry calls that act on the session of one port: send, the TX and RX packet calls, snapshot and close. |
| [registry-private.h](../adapters/registry/registry-private.h) | Registry entries and the functions the registry files share. Lists what each registry file holds. |
| [transport.c](../adapters/registry/transport.c), [client.c](../adapters/registry/client.c) | Generated Gracht calls, reply polling and directed event handlers. |

### sockets

| Source | Responsibility |
| --- | --- |
| [manager.c](../sockets/manager.c) | Socket RPC handlers, socket registry and notification worker. |
| [socket.c](../sockets/socket.c), [socket.h](../sockets/socket.h) | Socket objects, shared send/receive pipes and cleanup. |
| [domains/domains.c](../sockets/domains/domains.c), [domains/local.c](../sockets/domains/local.c) | Domain dispatch and local socket communication. |
| [domains/internet.c](../sockets/domains/internet.c) | AF_INET datagram sockets on the Internet socket layer of the stack: opening and closing them there, the deferred replies of bind and connect, the hooks of the layer, the addresses, `SO_ERROR` and `SO_BROADCAST`. |

### stack

The stack directories are grouped into six layers from lowest to highest:
`base/`, `routing/`, `wire/`, `core/`, `protocols/` and `api/`. Paths below are
relative to `stack/`.

| Source | Responsibility |
| --- | --- |
| [base/types/netaddr.h](../stack/base/types/netaddr.h) | IPv4 and IPv6 address values with their comparison, validity, scope and zone rules. |
| [base/types/ifref.h](../stack/base/types/ifref.h), [base/types/linkdefs.h](../stack/base/types/linkdefs.h) | Interface and binding reference values with their comparison, plus link framing, hardware address size and Ethernet header size. |
| [base/types/ipdefs.h](../stack/base/types/ipdefs.h) | Header sizes of IPv4 and IPv6. |
| [base/util/nettime.h](../stack/base/util/nettime.h), [base/util/random.h](../stack/base/util/random.h), [base/util/timer.h](../stack/base/util/timer.h), [base/util/scheduler.h](../stack/base/util/scheduler.h) | Time values, random callback type, timer queue and bounded work scheduler. |
| [base/util/slot.h](../stack/base/util/slot.h), [base/util/indexlist.h](../stack/base/util/indexlist.h) | Shared helpers for tables of records: slot and generation references, slot tables, free lists and record index lists. |
| [base/util/cacheline.h](../stack/base/util/cacheline.h) | Cache line size. |
| [base/util/gate.h](../stack/base/util/gate.h) | Shutdown gate that waits for threads still inside an object. |
| [base/util/testhook.h](../stack/base/util/testhook.h) | Pause hooks that host tests use when `NET_CORE_TEST_HOOKS` is defined. |
| [base/packet/packet.h](../stack/base/packet/packet.h), [base/packet/packet.c](../stack/base/packet/packet.c) | Packet descriptors: references, reading, importing, cloning and releasing. |
| [base/packet/context.c](../stack/base/packet/context.c), [base/packet/builder.c](../stack/base/packet/builder.c), [base/packet/metadata.c](../stack/base/packet/metadata.c) | Packet context, packet building and per-packet metadata. |
| [base/packet/storage.h](../stack/base/packet/storage.h), [base/packet/storage.c](../stack/base/packet/storage.c) | Storage pools and returning external storage to its backend. |
| [base/packet/checksum.h](../stack/base/packet/checksum.h) | The Internet checksum. |
| [base/packet/frame.h](../stack/base/packet/frame.h) | Frame written straight into an adapter slot. The bridge hands one out with `NetBridgeTxBegin`, see the [direct transmit build design](tx-direct-build-design.md). |
| [routing/tables/interface.h](../stack/routing/tables/interface.h), [routing/tables/route.h](../stack/routing/tables/route.h), [routing/tables/address.h](../stack/routing/tables/address.h) | Logical interfaces and adapter bindings, static routes and path selection, interface addresses and source selection. |
| [routing/output/output.h](../stack/routing/output/output.h), [routing/output/output.c](../stack/routing/output/output.c) | Interface of IP output (`NetOutputSend`), the engine object with the functions of each address family, and the query for a path. |
| [routing/output/output-send.c](../stack/routing/output/output-send.c) | Sending one packet: choosing, writing the frame, and handing it to the bridge or to the neighbor cache. Also sends and ends the frames that waited. |
| [routing/output/output-select.c](../stack/routing/output/output-select.c), [routing/output/output-private.h](../stack/routing/output/output-private.h) | Path and source selection with path MTU, and the engine structure that the output files share. |
| [routing/output/neighbor.h](../stack/routing/output/neighbor.h), [routing/output/neighbor.c](../stack/routing/output/neighbor.c) | Neighbor cache filled by ARP: entry states, next-hop resolution, the frames that wait for an answer, retries, expiry, eviction and flushing. |
| [wire/link/ethernet.h](../stack/wire/link/ethernet.h), [wire/link/ethernet.c](../stack/wire/link/ethernet.c) | Ethernet II decoding, EtherType dispatch and Ethernet header writing. The driver pads short frames. |
| [wire/bridge/bridge.h](../stack/wire/bridge/bridge.h), [wire/bridge/bridge.c](../stack/wire/bridge/bridge.c) | Bridge to the adapter hooks: creation, registry hook table, shutdown and counters. |
| [wire/bridge/ports.c](../stack/wire/bridge/ports.c), [wire/bridge/rx.c](../stack/wire/bridge/rx.c), [wire/bridge/tx.c](../stack/wire/bridge/tx.c), [wire/bridge/tx-results.c](../stack/wire/bridge/tx-results.c) | Adapter port table, receive buffer lists and return, transmit slots and completion results. [wire/bridge/bridge-private.h](../stack/wire/bridge/bridge-private.h) holds shared bridge records. |
| [core/module.h](../stack/core/module.h) | Protocol module interface: what the stack offers (`NetModuleServices_t`) and what a module offers (`NetModule_t`). |
| [core/core.h](../stack/core/core.h), [core/core.c](../stack/core/core.c) | Stack object: creation, shutdown, command submission, module services and bridge access. |
| [core/pass.c](../stack/core/pass.c), [core/ingress.c](../stack/core/ingress.c), [core/lifecycle.c](../stack/core/lifecycle.c), [core/command-handlers.c](../stack/core/command-handlers.c), [core/modules.c](../stack/core/modules.c) | Bounded worker passes, receive path, interface lifecycle updates (including adding 255.255.255.255/32 per Ethernet interface), worker commands and module dispatch. [core/core-private.h](../stack/core/core-private.h) holds shared state. |
| [core/command.h](../stack/core/command.h), [core/command-queue.h](../stack/core/command-queue.h) | Worker commands for other threads and the queue that carries them to the worker. |
| [protocols/ipv4/arp.h](../stack/protocols/ipv4/arp.h), [protocols/ipv4/arp.c](../stack/protocols/ipv4/arp.c) | ARP for IPv4 over Ethernet: message codec, replies, sender learning and the requests of the neighbor cache. |
| [protocols/ipv4/ipv4.h](../stack/protocols/ipv4/ipv4.h), [protocols/ipv4/ipv4.c](../stack/protocols/ipv4/ipv4.c) | IPv4 receive checks, protocol dispatch and output frame builder. |
| [protocols/ipv4/icmp.h](../stack/protocols/ipv4/icmp.h), [protocols/ipv4/icmp.c](../stack/protocols/ipv4/icmp.c) | ICMP echo reply and rate-limited destination unreachable errors. |
| [protocols/transport/ports.h](../stack/protocols/transport/ports.h), [protocols/transport/ports.c](../stack/protocols/transport/ports.c) | Transport port table: conflict rules, ephemeral ports and socket lookup. |
| [protocols/udp/udp.h](../stack/protocols/udp/udp.h), [protocols/udp/udp.c](../stack/protocols/udp/udp.c), [protocols/udp/udp-private.h](../stack/protocols/udp/udp-private.h) | UDP socket records, bind, connect, close and broadcast option state. |
| [protocols/udp/send.c](../stack/protocols/udp/send.c) | UDP datagram construction, checksums, pinned interface sends and submission to output. |
| [protocols/udp/receive.c](../stack/protocols/udp/receive.c) | UDP length and checksum checks, socket lookup and ICMP port unreachable on misses. |
| [api/inet/inet.h](../stack/api/inet/inet.h) | Public Internet socket interface for `sockets/`. Names nothing else in the stack. |
| [api/inet/inet-module.h](../stack/api/inet/inet-module.h), [api/inet/inet.c](../stack/api/inet/inet.c), [api/inet/control.c](../stack/api/inet/control.c) | Internet socket module (`NetInetAdd`), socket lifecycle, the request slot for bind, connect and listen, and options. |
| [api/inet/send.c](../stack/api/inet/send.c), [api/inet/receive.c](../stack/api/inet/receive.c), [api/inet/inet-private.h](../stack/api/inet/inet-private.h) | Send and receive pipe transfers and socket notifications. |
| [api/control/control.h](../stack/api/control/control.h), [api/control/control-module.h](../stack/api/control/control-module.h), [api/control/control.c](../stack/api/control/control.c) | Narrow worker-side configuration interface (`NetControlAdd`, `NetControlSetHooks`, table writes, timers and random values) for `ifconfig/`. See [configuration-design.md](configuration-design.md). |

### ifconfig

Interface configuration sits on top of the stack, using `stack/api/control/control.h`
and `stack/protocols/udp/udp.h`.

| Source | Responsibility |
| --- | --- |
| [ifconfig.h](../ifconfig/ifconfig.h), [ifconfig.c](../ifconfig/ifconfig.c), [ifconfig-private.h](../ifconfig/ifconfig-private.h) | Interface policy (setting Ethernet adapters administratively up and running DHCPv4), control hooks, per-interface state queries and the walk over all interfaces (`NetIfconfigNextInterface`). |
| [dhcp.c](../ifconfig/dhcp.c) | Connects one pure DHCP client core per interface slot to `control.h`, the shared UDP socket on 0.0.0.0:68 and the 1472-byte reply copy buffer. |
| [dhcp/client.h](../ifconfig/dhcp/client.h), [dhcp/client.c](../ifconfig/dhcp/client.c), [dhcp/client-private.h](../ifconfig/dhcp/client-private.h) | Pure DHCPv4 client core driven by bytes, timestamps and `NetDhcpClientCallbacks_t`. Includes only `stack/base/types`. |
| [dhcp/lease.c](../ifconfig/dhcp/lease.c), [dhcp/message.c](../ifconfig/dhcp/message.c) | Lease validation, timestamp math and BOOTP/DHCP wire codec on raw byte buffers. |

### runtime

The runtime lives outside `stack/` and owns the worker thread, monotonic clock,
protocol assembly and `ifconfig` lifecycle.

| Source | Responsibility |
| --- | --- |
| [protocols.h](../runtime/protocols.h), [protocols.c](../runtime/protocols.c) | Protocol module list (`NetProtocolsAdd`) and fixed protocol limits. |
| [random.h](../runtime/random.h), [random.c](../runtime/random.c) | Placeholder PRNG seeded from monotonic and wall time until Vali has a kernel entropy source. |
| [runtime.h](../runtime/runtime.h), [runtime.c](../runtime/runtime.c) | Starts and stops the stack, `ifconfig` and the worker job, initializes the adapter registry, and installs and removes the adapter hooks. Has the worker run functions for other threads (`NetworkRuntimeCallWorker`). Frees `ifconfig` only after `NetCoreDestroy` succeeds. |
| [interfaces.c](../runtime/interfaces.c) | The interface query of other jobs: hands it to the stack worker, waits at most 5 seconds and returns the answer. |
| [latency.h](../runtime/latency.h), [latency.c](../runtime/latency.c) | The rule that decides when the worker reports its latency. Apart from the worker loop, so host tests can build it. |
| [worker.c](../runtime/worker.c), [config.c](../runtime/config.c), [adapters.c](../runtime/adapters.c), [runtime-private.h](../runtime/runtime-private.h) | Worker loop, the work source for driver messages, clock, wait handling, stack limits and adapter registry backend. |

### Outside netd

| Source | Responsibility |
| --- | --- |
| [ddk/byteorder.h](../../../librt/libddk/system/include/ddk/byteorder.h) | Reading and writing numbers in network byte order. The header is part of the DDK, since the drivers use the same helpers. |
| [ds/streambuffer.h](../../../librt/libds/include/ds/streambuffer.h) | The streambuffers that the pipes of a socket are. `streambuffer_packet_spans` gives the place of packet bytes in the ring, so the stack copies payloads between a pipe and a frame without a buffer in between. |
| [netadapter.gr](../../../protocols/contracts/netadapter.gr) | Driver contract, wire structures and replay rules. |
| [netconfig.gr](../../../protocols/netconfig.gr), [apps/ifconfig](../../../apps/ifconfig/main.c) | Contract of the network configuration service, and the tool that prints its answers. |
| [Virtio network driver](../../../modules/virtio/net/docs/README.md) | The Virtio side of the driver: queues, the header in the slot, notifications and teardown. |
| [modules/eth/common](../../../modules/eth/common) | The driver side of the contract, shared by the Virtio, e1000e, GENET, RP1 GEM and USB CDC drivers: sessions, pools, batches and saved results. |
| [CMakeLists.txt](../CMakeLists.txt), [test targets](../../../testing/CMakeLists.txt) | Production source list and optional regression suites. |

When changing a protocol or packet lifetime, update the corresponding flow and
recovery rules here. The contract defines wire behavior; these documents explain
how netd implements and uses it.

## Include rules and table writers

Every directory in netd includes headers from its own folder and from the entries
in its row below. Inside `stack/`, the six layer folders enforce a strict order:
`base`, `routing`, `wire`, `core`, `protocols`, `api`. Lower layers never include
higher ones. Stack rows omit the `stack/` prefix.

| Directory | May include from |
| --- | --- |
| `base/types`, `base/util` | Nothing else in netd. |
| `base/packet` | `base/types`, `base/util` |
| `routing/tables` | `base/types`, `base/util`, `base/packet` |
| `routing/output` | `base/types`, `base/util`, `base/packet`, `routing/tables` |
| `wire/link` | `base/types`, `base/util`, `base/packet` |
| `wire/bridge` | `base/types`, `base/util`, `base/packet`, `routing/tables`, `adapters/registry` |
| `core/module.h` | `base/types`, `base/util`, `base/packet`, `wire/link`, `routing/tables`, `routing/output` |
| `core` | `base/types`, `base/util`, `base/packet`, `wire/link`, `routing/tables`, `routing/output`, `wire/bridge`, `core/module.h` |
| `protocols/ipv4` | `base/types`, `base/util`, `base/packet`, `wire/link`, `routing/tables`, `routing/output`, `core/module.h` |
| `protocols/transport` | `base/types`, `base/util` |
| `protocols/udp` | `base/types`, `base/util`, `base/packet`, `routing/tables`, `routing/output`, `protocols/ipv4`, `protocols/transport`, `core/module.h` |
| `api/inet/inet.h` | Nothing else in netd. |
| `api/inet` | `base/types`, `base/util`, `base/packet`, `routing/tables`, `routing/output`, `protocols/ipv4`, `protocols/transport`, `protocols/udp`, `protocols/tcp`, `core/module.h`, `api/inet/inet.h` |
| `api/control` | `core/module.h`, `api/control/control.h` |
| `ifconfig/dhcp` | `stack/base/types` |
| `ifconfig` | `stack/base/types`, `ifconfig/dhcp`, `stack/api/control/control.h`, `stack/protocols/udp/udp.h`, `stack/base/packet/packet.h` |
| `runtime` | Every stack directory except `protocols/transport`, plus `ifconfig` and `adapters/registry`. |
| `sockets` | `stack/api/inet/inet.h` |
| `adapters/session` | Nothing else in netd. |
| `adapters/registry` | `adapters/session` |
| `main.c`, `netconfig.c` | `adapters/registry`, `runtime`, `sockets` |

Three headers act as narrow boundaries. `stack/core/module.h` lets protocols and
the Internet socket layer talk to the stack without seeing `core.h` or the bridge.
`stack/api/inet/inet.h` is the sole stack header `sockets/` can include, hiding
UDP, TCP and packets behind plain types. `stack/api/control/control.h`
gives `ifconfig/` interface events, timers, random values and table write calls
without handing out `NetModuleServices_t` or letting `ifconfig/` register as a
protocol module.

`testing/net/core_test.py` checks both these include rules and the table-writer
rule before compiling any test. Only `stack/routing/tables/`, `stack/core/` and
`stack/api/control/` may call `NetAddressTableAdd`, `NetAddressTableRemove`,
`NetAddressTableSetLifetimes`, `NetRouteTableAdd`, `NetRouteTableRemove` or
`NetInterfaceTableSetAdminState`. Protocol modules only read those tables.
