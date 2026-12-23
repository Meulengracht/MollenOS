# Interface configuration on top of the stack

[Documentation index](README.md)

Status: implemented. The DHCPv4 client now lives outside the packet stack in
[ifconfig/](../ifconfig/ifconfig.h), driven through
[stack/api/control/control.h](../stack/api/control/control.h) and
[stack/protocols/udp/udp.h](../stack/protocols/udp/udp.h). The runtime moved
to [runtime/](../runtime/runtime.h) and `stack/` is grouped into six layers.

The client of [dhcp-client-design.md](dhcp-client-design.md) was built as a
protocol module inside the stack, like ARP or IPv4. It is not a protocol of
the stack, though. It decides what an interface should look like, runs the
lease protocol over UDP and writes the result into the interface, address
and route tables. This note moves it on top of the stack and splits it the
way the adapter code is split: a core that knows nothing of the stack and is
driven by host tests with bytes and times, and a small part that connects
the core to the stack.

## What was checked in the sources

- The DHCP module sets only `Name`, `Context`, `OnTimer`,
  `OnInterfaceEvent`, `Quiesce` and `Destroy` on its `NetModule_t`
  (`NetDhcpAdd` in `stack/dhcp/dhcp.c`). It has no EtherType, no work source
  and no pass-end hook. Everything it gets from the stack comes through
  interface events, timers and its UDP socket.
- Only the DHCP module writes a table outside `core/`. `dhcp.c` calls
  `NetInterfaceTableSetAdminState`, `NetRouteTableAdd` (for
  255.255.255.255/32) and `NetAddressTableSetLifetimes`. `lease.c` calls
  `NetAddressTableAdd`, `NetAddressTableRemove`, `NetRouteTableAdd` and
  `NetRouteTableRemove`. ARP, IPv4, ICMP, UDP, the operation engine and the
  Internet sockets only read tables. (The operation engine was removed on
  2026-12-23.)
- `NetUdpSocketSendBytesOn` has one caller, the DHCP client. In
  `udp/send.c` a non-NULL interface pins the interface and also sets
  `Target.Broadcast` to `NET_OUTPUT_BROADCAST_ALLOWED`, whatever the
  `SO_BROADCAST` option of the socket says.
- `testing/net/udp_test.c` and `inet_test.c` each have an
  `AddBroadcastRoute` helper that adds 255.255.255.255/32 by hand, "as a DHCP
  client does". Without DHCP, an application with `SO_BROADCAST` cannot send
  to 255.255.255.255, since no route matches it.
- `NetDhcpGetInterface` and `NetDhcpGetStats` have no caller in netd. The
  runtime drops its pointer to the client after adding it.
- The worker commands (`NET_COMMAND_ADDRESS_ADD`, `NET_COMMAND_ROUTE_ADD`,
  `NET_COMMAND_SET_ADMIN_STATE` and the others) have no production caller.
  They are the way in for other threads and stay. Since 2026-12-23
  `NET_COMMAND_CALL` has one: the interface query (section 4).
- A reply is copied out of its packet into the reply buffer of the client, and
  `NetDhcpReadReply` reads the fixed fields and the options there.
- The stack does not reassemble IPv4 fragments, so a UDP payload always fits
  one frame. The adapter MTU is at most 1500 bytes unless a driver asks for
  more (`NET_ADAPTER_MTU_AUTO` in `adapters/session/session.h`), which makes
  1472 bytes the largest UDP payload in practice.
- The modules quiesce in the order they were added (`NetCoreShutdown` in
  `core/core.c`). DHCP is added after UDP, so it closes its UDP socket while
  UDP still runs. The module `Quiesce` function gets no time.
- `stack/runtime/` holds the thread, the clock and the protocol list, but it
  is not part of the packet stack. Nothing in `stack/` includes it except
  itself and `main.c`.
- The 185 quoted includes of `stack/` were checked against the layer folders
  of section 6. None points from a lower layer to a higher one.

## 1. The stack adds the limited broadcast route

`core/lifecycle.c` adds 255.255.255.255/32, without a next hop, when it adds
an Ethernet adapter interface. The route goes away with the interface, as
every route does. The DHCP client no longer adds it, and no test adds it by
hand.

This is a deliberate change. An application with `SO_BROADCAST` can now
send to 255.255.255.255 on an interface whether DHCP runs or not. Without
`SO_BROADCAST` the send is still refused, by output selection.

## 2. A pinned UDP send only pins the interface

`NetUdpSocketSendBytesOn` pins the interface. The caller can also require
0.0.0.0 as the source of a limited broadcast. Whether a
broadcast is allowed always follows the option of the socket
(`NetUdpSocketSetBroadcast`). The DHCP socket sets the option once, right
after it is bound. The datagrams on the wire are the same.

The rule that lets a pinned limited broadcast leave from 0.0.0.0 stays in
output selection. Its comments state the rule of RFC 1122 section 3.2.1.3
(a host may use 0.0.0.0 as its source while it learns its own address) and
no longer name DHCP as the user.

## 3. `stack/api/control/`: interface configuration on the worker

A module inside `stack/api/` exposes one narrow header,
[control.h](../stack/api/control/control.h). It plays the same boundary role
for interface configuration that `inet.h` plays for `sockets/`. Inside the
stack it registers as a `NetModule_t` and forwards interface events, timers and
quiesce to one registered user.

The user sees:

- `NetControlHooks_t`, installed once via `NetControlSetHooks` before the
  worker starts: `OnInterfaceEvent(context, now, event)`,
  `OnTimer(context, now, targetId, targetGeneration)` and `Quiesce(context)`.
  All three run on the stack worker. `Quiesce` takes no timestamp because
  `NetModule_t.Quiesce` receives none.
- Worker-only calls: `NetControlGetInterfaceCapacity` (so `ifconfig` can size
  its per-slot array), `NetControlGetInterface`, `NetControlSetAdminState`,
  `NetControlAddAddress`, `NetControlRemoveAddress`,
  `NetControlSetAddressLifetimes`, `NetControlAddRoute`,
  `NetControlRemoveRoute`, `NetControlStartTimer`, `NetControlCancelTimer` and
  `NetControlRandom`.

`NetProtocolsAdd` adds the control module last, right after UDP, TCP and
inet. Modules quiesce in registration order, so UDP stops accepting new sockets
before `ifconfig`'s `Quiesce` hook cancels its timers and closes its port 68
socket.

Worker commands remain the thread-safe path for other threads, ending in the
same table functions. `testing/net/core_test.py` enforces that only
`stack/routing/tables/`, `stack/core/` and `stack/api/control/` call any of
the six table-writing functions. Protocol modules only read.

## 4. The client core and `ifconfig/`

The client is split in two.

[ifconfig/dhcp/](../ifconfig/dhcp/client.h) holds the pure client core: state
machine, retransmission math, wire codec and lease validation. It includes only
`stack/base/types` (`netaddr.h` and `linkdefs.h`) and defines
`NET_DHCP_TIME_NONE` as `UINT64_MAX`, checked against `NET_TIME_NONE` with a
static assertion in `ifconfig/dhcp.c`. No packet, table, UDP or timer header
enters that folder. It takes raw reply bytes and timestamps, and calls out
through `NetDhcpClientCallbacks_t`:

| Callback | What `ifconfig/dhcp.c` does |
| --- | --- |
| `Send` | Opens the port 68 UDP socket on demand and sends from 0.0.0.0 or the leased address, pinned to the interface. |
| `StartTimer`, `StopTimer` | Schedules or cancels the slot's single timer through `control.h`. |
| `ApplyLease` | Takes `enum NetDhcpLeaseAction`: installs the address and routes with rollback on `NET_DHCP_LEASE_INSTALL`, or updates lifetimes with `NetControlSetAddressLifetimes` on `NET_DHCP_LEASE_EXTEND`. |
| `RemoveLease` | Removes the default route, subnet route and address through `control.h`. |
| `Random` | Draws a 32-bit value from `NetControlRandom`. |
| `GetLinkAddress` | Reads the current MAC from `NetControlGetInterface`. |

`NetDhcpClient_t` is a complete type, so `ifconfig/dhcp.c` stores one per
interface slot without extra allocations. Every slot shares one
`NetDhcpStats_t`.

[ifconfig/ifconfig.c](../ifconfig/ifconfig.c) holds the policy and control
hooks. When an Ethernet adapter interface is added, it calls
`NetControlSetAdminState` to bring it up and starts a DHCP client on that slot.
`NetIfconfigGetInterface` exposes the mode (`enum NetIfconfigMode`) and active
DHCP state and lease in one place.

`NetIfconfigNextInterface` lists the interfaces one by one, in the order of
their zones. The [network configuration service](../../../protocols/netconfig.gr)
is built on it. Its handler runs on another job, so
[runtime/interfaces.c](../runtime/interfaces.c) submits a `NET_COMMAND_CALL`
that calls the function on the stack worker, and waits for the answer
([threading.md](threading.md)). The service only reads. The `ifconfig` tool
prints what it returns, with the DNS servers of the lease.

`ifconfig/` may include `stack/base/types`, `ifconfig/dhcp`,
`stack/api/control/control.h`, `stack/protocols/udp/udp.h` and
`stack/base/packet/packet.h`. It receives no `NetModuleServices_t`.

### Copying a received reply

The core takes bytes, so the connecting part copies the UDP payload out of
its packet into a buffer of 1472 bytes (`NET_IFCONFIG_DHCP_MAX_REPLY`), the
largest UDP payload of a 1500-byte IP packet. There is one buffer for all
interfaces, since all of them run on the stack worker. A larger payload is
dropped and counted in a new drop reason, `NET_DHCP_DROP_TOO_LONG`. Such a
reply cannot come from a server that follows RFC 2131 to this client: the
client sends no maximum message size (option 57), so a server keeps its
replies to 576-byte IP packets.

The order of the drop reasons stays as it is. A payload that the client
cannot read is `MALFORMED` before it is `NOT_OURS`, also on an interface
that runs no client. A failed copy is `INTERNAL`.

## 5. Where it runs, and the order of a stop

`ifconfig` runs on the stack worker, as the DHCP module does. That keeps
the rule that only the worker writes the tables, and adds no thread, lock
or queue.

The runtime adds the protocols, creates `ifconfig` with the control module
and UDP, and starts the worker. At the stop, the control module calls the
`Quiesce` hook from the shutdown of the stack, and `ifconfig` stops its
timers and closes its socket. The runtime frees `ifconfig` only after
`NetCoreDestroy` succeeded, so no hook and no UDP callback can run after
the free. The same order holds when the start fails.

`stack/runtime/` moves to `services/netd/runtime/`. `stack/` then holds no
thread, no clock and no DHCP. `NetProtocolsAddDhcp` and
`NetProtocolModules_t.Dhcp` go.

## 6. The stack directories are grouped into layers

The directories that stay in `stack/` move into layer folders. A layer
includes only the layers below it.

| Folder | Holds | May include |
| --- | --- | --- |
| `stack/base/` | `types`, `util`, `packet` | Nothing else in netd. |
| `stack/routing/` | `tables`, `output` | `base` |
| `stack/wire/` | `link`, `bridge` | `base`, `routing`, and `adapters/registry` for the bridge. |
| `stack/core/` | The stack object. It stays one directory. | `base`, `routing`, `wire` |
| `stack/protocols/` | `ipv4` (ARP, IPv4, ICMP), `udp`, `transport` | `base`, `routing`, `wire`, `core/module.h` |
| `stack/api/` | `inet`, `control`, and `operations` until 2026-12-23 | Everything below. |

The rules between directories of one layer stay as they are. For example
`tables` does not include `output`, and `transport` includes only `base`.
This step moves files and rewrites include paths. It changes no other line.

## 7. Costs and tests

| Item | Cost |
| --- | --- |
| Broadcast route | One route per Ethernet interface, added with the interface. The route table already held it on every DHCP interface. |
| Pinned send | None. One branch less in `__SendDatagram`. |
| Control module | One function call more for each interface event and each DHCP timer. Nothing per packet. |
| Reply copy | One copy of at most 1472 bytes per datagram to UDP port 68. Other traffic is not copied. The buffer is 1472 bytes, once. |
| Client core | One `NetDhcpClient_t` per interface slot, as the record of today. |

Tests:

- `control_test.c` drives the control module on a real stack: the hooks get
  the events, the timers and quiesce, in the right order relative to UDP,
  and every function reaches its table.
- `dhcp_client_test.c` drives the client core with bytes and times and no
  stack at all. It covers the state machine, retransmission, the message
  format and the lease rules. The mutations of `core_test.py` that test core
  logic move to it.
- `dhcp_test.c` stays the end-to-end suite on the whole stack. It loses the
  cases that the core suite now covers.
- `core_test.py` checks the new include rules, including the layer rule,
  and that only `core/` and `control/` write the tables.

## 8. Decisions

The owner decided these on 2026-12-10.

1. The client runs inside netd, on the stack worker. It is not a separate
   service. A separate service would need a configuration RPC, interface
   events over IPC and a socket option to pin an interface. The core has no
   stack include, so that step stays possible later.
2. The boundary is the new `stack/control/` header. The client is no
   `NetModule_t` and gets no `NetModuleServices_t`.
3. DHCP and the runtime move out of `stack/`, and the stack directories are
   grouped into layer folders (section 6).
4. The new part is named `ifconfig`. The name `config` is taken by
   `runtime/config.c`.
