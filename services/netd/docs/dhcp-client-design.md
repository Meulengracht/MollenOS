# DHCPv4 client

[Documentation index](README.md)

Status: implemented. The original phases B1 to B4 built the client inside the
stack, and the later refactoring in [configuration-design.md](configuration-design.md)
moved it out of `stack/` into [ifconfig/](../ifconfig/ifconfig.h) and
[ifconfig/dhcp/](../ifconfig/dhcp/client.h) on top of
[stack/api/control/control.h](../stack/api/control/control.h). The QEMU
runners serve DHCP for every network test image.

The client assigns each Ethernet interface an IPv4 address, subnet route and
default route at runtime following RFC 2131 and RFC 2132. Interface policy
lives in [ifconfig/ifconfig.c](../ifconfig/ifconfig.c), the stack connector
lives in [ifconfig/dhcp.c](../ifconfig/dhcp.c), and the pure state machine and
wire codec live in [ifconfig/dhcp/](../ifconfig/dhcp/client.h).

## What was checked in the sources

- At `NET_INTERFACE_EVENT_ADDED` the interface is administratively down, has
  no adapter and has an all-zero MAC. The MAC arrives with the attach. Nothing
  in production sets an interface up. Only the static test module, which this
  work removed, did, so the client has to do it too.
- The interface becomes usable after `ADDED` and `ATTACHED`, when
  `__UpdateBindingState` in [lifecycle.c](../stack/core/lifecycle.c) sets the
  adapter state and the carrier. No module hears of that.
- Sending from 0.0.0.0 to 255.255.255.255 fails three times over today.
  `NetAddressTableAdd` refuses the unspecified address, so it can never be a
  source. `__InterfaceFits` in [output-select.c](../stack/routing/output/output-select.c)
  refuses every interface without a source, which gives `OS_EHOSTUNREACHABLE`,
  or `OS_ENETUNREACH` when no route matches. The ARP resolver refuses every
  next hop that is not unicast, which the engine turns into
  `OS_EHOSTUNREACHABLE`.
- Once a default route exists, a datagram to 255.255.255.255 matches it and
  would leave as a unicast frame to the gateway. Nothing uses that yet.
- `__IsForThisHost` in [ipv4.c](../stack/protocols/ipv4/ipv4.c) drops 255.255.255.255
  and every address that is not assigned yet. `ipv4_test.c` checks that drop.
- UDP sockets have no interface. A wildcard socket finds every datagram to its
  port: `NetPortTableLookup` takes 255.255.255.255 as a local address and only
  refuses 0.0.0.0. `NetUdpDatagram_t` already carries the arrival interface.
- ICMP port unreachable is already held back for a destination that is not
  unicast (`__MaySendError`). An echo request to 255.255.255.255 would be
  answered, though, once IPv4 accepts it.
- The worker commands (`NET_COMMAND_ADDRESS_ADD`, `NET_COMMAND_ROUTE_ADD`)
  exist for other threads. The client runs on the worker and calls the
  tables directly, as the static test module did. Lifetimes make an address
  invalid at `ValidUntil` without removing it, and routes never expire, so
  the client removes both itself.
- `runtime/random.h` may not be included from a stack protocol directory. The
  stack exposes random numbers through `NetModuleServices_t.Random`
  (`NetRandomFn_t` in `stack/util/random.h`), which the runtime seeds once on
  `NetworkRuntime_t`. Both UDP and DHCP draw from that service, and DHCP reads
  its interface record count from `NetInterfaceTableGetCapacity`. The numbers
  can be guessed, which matters little for DHCP, since it has no protection
  against a host on the link anyway.
- `NetPacketCopyTo` copies a reply into the reply buffer of the client, which
  reads the option list there.
- `testing/net/core_test.py` has no mutation check today.

## 1. The state machine

Each interface has one record with `enum NetDhcpState`. `NONE` marks a record
without an interface. The record keeps the interface reference, the
transaction ID, the server, the offered address and the lease. It has one
timer in the module timer queue, and its deadline is the next step of the
state. The event names the module, the record slot (the interface slot) and
the interface generation, so a timer of a removed interface does nothing.

| State | Sends | Timer | Ends when |
| --- | --- | --- | --- |
| `INIT` | Nothing | Start delay, random up to 1 s after `LINK_UP`, 10 s after a lease that could not be applied, or 1 to 64 s after a NAK | The timer fires with the link up: a new transaction ID, DISCOVER, `SELECTING`. |
| `SELECTING` | DISCOVER, broadcast, from 0.0.0.0, BROADCAST flag set | Retransmit after 4, 8, 16, 32, then 64 s, each +-1 s at random | The first OFFER whose lease the client could take: REQUEST, `REQUESTING`. |
| `REQUESTING` | REQUEST, broadcast, from 0.0.0.0, with the requested address (50) and the server (54), same transaction ID | Same backoff, at most 4 sends | ACK: apply the lease, `BOUND`. NAK from the chosen server: `INIT` with the NAK delay. No answer after the fourth send: `INIT` without a delay. |
| `BOUND` | Nothing | T1 | T1: REQUEST unicast to the server, from the leased address, ciaddr set, new transaction ID, `RENEWING`. An infinite lease has no timer. |
| `RENEWING` | REQUEST unicast to the server | Half the time left to T2, at least 60 s, never past T2 | ACK: update the lease, `BOUND`. NAK: remove the lease, `INIT` with the NAK delay. T2: REQUEST broadcast with ciaddr, `REBINDING`. |
| `REBINDING` | REQUEST broadcast, from the leased address | Half the lease time left, at least 60 s, never past the end | ACK: `BOUND`. NAK: remove the lease, `INIT` with the NAK delay. The end of the lease: remove it, `INIT` without a delay. |
| `REBOOTING` | REQUEST, broadcast, from 0.0.0.0, BROADCAST flag set, with the requested address (50), without a server (54), ciaddr zero, new transaction ID | 1 s after `LINK_UP`, then the same backoff as `SELECTING`, at most 2 sends | ACK: update the lease, `BOUND`. NAK: remove the lease, `INIT` with the NAK delay. No answer after the second send: `SELECTING` with the lease still installed. |

T1 and T2 come from options 58 and 59, or are 1/2 and 7/8 of the lease. Both
count from the last REQUEST that was sent before the ACK. An ACK with another
address, prefix or router than the installed lease replaces the old
configuration. The same values only move the lifetimes
(`NetAddressTableSetLifetimes`).

The address, the server, the lease time and the subnet mask must be usable. An
OFFER and an ACK are checked by the same function, `NetDhcpMakeLease`. One that
fails is counted and dropped, so a bad server that answers first cannot keep the
client from a good one. A lease can do without everything else:

- A router (option 3) that is 0.0.0.0, a broadcast, loopback or multicast
  address is left out. The lease then has no default route, and a warning is
  logged when it is installed.
- T1 after T2, or T2 after the end of the lease, gives both their defaults.
- Options 3, 6, 58 and 59 of a wrong size count as not sent.

The NAK delay is 1 s. It doubles with each further NAK up to 64 s and starts
over once a lease was applied, so a server that offers an address and then
refuses it is not asked at network speed.

### The check after a link change

The next `LINK_UP` can be on another network. A client with a lease goes to
`REBOOTING` then and asks if its address is still right. This is the INIT-REBOOT
procedure of RFC 2131 section 3.2, used for a link change. The address and the
routes stay installed meanwhile.

The REQUEST waits for 1 s after each `LINK_UP`. A link that goes up and down all
the time therefore gets at most one per second.

A server that does not know the client stays silent (RFC 2131 section 4.3.2).
After the second REQUEST without an answer the client sends DISCOVER, and the
old lease stays installed until a new one replaces it or until it ends. `INIT`,
`SELECTING` and `REQUESTING` can therefore have a lease. Its T1 and T2 start
nothing there, since only `BOUND` and `RENEWING` look at them. The one timer
fires for the next step of the state or for the end of the old lease, whichever
comes first. At the end the lease is removed and discovery starts again at once.

### The source address of a message

`ciaddr` decides it, as in table 5 and section 4.1 of RFC 2131. A message with
`ciaddr` zero leaves from 0.0.0.0. These are DISCOVER and the REQUEST of
`REQUESTING` and `REBOOTING`. The REQUEST of `RENEWING` and `REBINDING` has the
leased address in `ciaddr` and leaves from that address.

An interface without an address sends a pinned broadcast from 0.0.0.0 anyway.
During a check the old address is still installed, and a server on a new network
may drop a broadcast from an address of another network. The core therefore hands
`ciaddr` to its `Send` callback. When it is zero, [dhcp.c](../ifconfig/dhcp.c)
asks UDP for 0.0.0.0 with `NET_OUTPUT_UNSPECIFIED_SOURCE_REQUIRED`.

The replies need nothing new. The BROADCAST flag asks for a broadcast, which IPv4
takes on every interface that is up. An answer to the old address is taken too,
since that address is still assigned.

### Leases and interface events

Applying a lease adds the address (`NET_ADDRESS_PREFERRED`, both lifetimes at
the end of the lease), the subnet route without a next hop and, if option 3
names a router, the default route 0.0.0.0/0 through the first one. A step
that fails undoes the steps before it and logs an error. The record then goes
to `INIT` and starts again after 10 s, the wait RFC 2131 gives after a
DHCPDECLINE, so a server that keeps handing out an unusable lease is not
asked again at once.
Option 1 gives the prefix. Without it the class of the address gives it, and
a warning is logged.

Interface events: `ADDED` takes a record, sets the interface up and adds the
limited broadcast route (section 2). `REMOVED` cancels the timer and frees the
record, since the core removed the address and routes already. `LINK_UP`
starts the start delay of a record without a lease, and the check of a record
with one. `LINK_DOWN` and `DETACHED` stop an exchange without a lease, and the
record waits in `INIT` for the next `LINK_UP`. A record with a lease keeps it
through both, so a replaced driver keeps the lease. `BOUND`, `RENEWING` and
`REBINDING` also keep their timer. The other states go back to `BOUND`, where
the lease runs on. Sends that fail meanwhile are counted, and the timers try
again. ARP forgets the neighbors of the interface at both events.

The client keeps no lease over a restart of the machine, so it never starts in
`REBOOTING`.

A reply is accepted when op is 2, htype 1, hlen 6, the transaction ID is the
one of the record, chaddr is the MAC of the interface now, the magic cookie
is present and option 53 has a type the state expects. It must also arrive
on the interface of the record, from port 67. The client copies the whole
message into its reply buffer with `NetPacketCopyTo`, releases the payload and
then reads the fixed fields and the options. Option overload (52) is not read,
so options in sname and file are ignored. A DISCOVER or REQUEST is written into a 300-byte buffer
on the worker stack and sent with one span. The engine copies it into the
adapter slot.

## 2. Stack changes

| Item | File | Change | Why the code cannot do it now | Cost on the normal path |
| --- | --- | --- | --- | --- |
| Send | `output/output-select.c` | When `__SelectSource` finds no source, a request that is pinned to an interface (`HasInterface`), insists on no source and goes to 255.255.255.255 leaves from 0.0.0.0. `SourceRef` stays invalid and `SourceChange` is `NET_TIME_NONE`. The check after a link change added `Target.UnspecifiedSource`: `REQUIRED` makes the same kind of request leave from 0.0.0.0 on an interface with an address. Any other request that asks for it gets `OS_EINVALPARAMS`. | The address table refuses 0.0.0.0, and the filter refuses an interface without a source. | Two compares of `UnspecifiedSource` per selection and one for each route that is checked. The other test runs only where no source is found. |
| Send | Route table, data only | The client adds 255.255.255.255/32 on its interface, without a next hop, at `ADDED`. The longest prefix makes it win over the default route. The pin picks the right one of several interfaces. | No route matches the limited broadcast, or the default route catches it. | None. One route per interface. |
| Send | `ipv4/arp.c`, since 2026-12-23 `output/output-send.c` | `__Resolve` returns ff:ff:ff:ff:ff:ff with a fixed generation for 255.255.255.255, inside the branch that refuses non-unicast today. The ARP resolver is gone since 2026-12-23, and `NetOutputSend` gives every broadcast that link address itself. | The resolver refuses it with `OS_ENOTSUPPORTED`. | None. |
| Receive | `ipv4/ipv4.c` | `__IsForThisHost` also accepts 255.255.255.255 on a usable arrival interface, checked only after `NetAddressTableIsAssignedTo` said no. | It is dropped as `NET_IPV4_DROP_NOT_LOCAL`. | None for traffic to this host. Broadcast datagrams of other hosts reach UDP and are dropped there as `NO_SOCKET`, without ICMP. |
| Receive | `ipv4/icmp.c` | An echo request whose destination is not unicast gets no reply and is counted. | It would be answered once IPv4 accepts the broadcast. | One comparison per echo request. |
| Socket | `udp/udp.{h,c}` | `NetUdpSocketSendBytesOn` takes an interface and sets `Target.HasInterface`. It also takes the value of `Target.UnspecifiedSource`. `__SendDatagram` gets the interface pointer, and the two calls that exist pass NULL. One wildcard socket on 0.0.0.0:68 serves every interface, and a reply names its interface in `NetUdpDatagram_t`. | A send cannot name an interface, and a broadcast needs one. | One pointer test per datagram. |
| Socket | `udp/send.c`, `udp/udp.c`, later `output/output-select.c` | A send to 255.255.255.255 without an interface, and a connect to it, is refused with `OS_EPERMISSIONS`, which libos maps to EACCES. The Internet socket layer keeps the error for `SO_ERROR`. This check moved from UDP into output selection with `SO_BROADCAST`, which also covers directed broadcasts (see [broadcast-design.md](broadcast-design.md)). | The broadcast route of the client would let any socket send a broadcast. | One comparison per selection. |
| Address | `types/netaddr.{h,c}` | `NetAddressIsLimitedBroadcast`, which `NetAddressIsUnicast` now uses. | Four files need the same test. | None. |
| Lease | none | Address, lifetimes and routes use the table functions that exist. | Nothing is missing. | None. |

Server replies to 255.255.255.255 are the only ones a client without an
address can get. The client sets the BROADCAST flag in DISCOVER and in the
REQUEST of `REQUESTING`, so a server or relay that follows RFC 2131 section
4.1 broadcasts. A server that sends to the offered address anyway is not
supported. Accepting that would need a per-interface "expected address"
check in IPv4.

UDP needs one more socket record, so `MaxSockets` is 65 in
[protocols.c](../runtime/protocols.c): 64 for the Internet socket layer and one
for this client. (It was 81 until 2026-12-23, when closed sockets still kept
records.) The client's datagrams share the places of UDP in the bridge, so busy
sockets can make a send fail with `OS_EBUSY`, and the retransmission covers that.

## 3. New mechanisms

| # | Mechanism | Why nothing existing does the job | Cost per packet |
| --- | --- | --- | --- |
| 1 | The DHCP client module `stack/dhcp/`: a configuration source with a record per interface (state enum), one timer per interface with a private timer kind, and DHCP messages. | Only the test module configures interfaces, with a fixed address. | None. No EtherType, no work source, no pass-end hook. It only sees datagrams to UDP port 68. |
| 2 | A limited broadcast route (255.255.255.255/32) per client interface. | Item "Send" above. The route table takes it as it is. | None. |
| 3 | Source 0.0.0.0 for a pinned limited broadcast on an interface without an address. | The address table and the source filter refuse it. | None (failure branch). |
| 4 | ARP maps 255.255.255.255 to the Ethernet broadcast address. | The resolver refuses non-unicast. | None (failure branch). |
| 5 | IPv4 accepts the limited broadcast, and ICMP does not answer an echo request to it. | It is dropped today. | None for local unicast. One comparison per echo request. |
| 6 | A UDP send pinned to one interface (`NetUdpSocketSendBytesOn`), and the refusal of every other send or connect to 255.255.255.255 with `OS_EPERMISSIONS`. | A UDP send has no interface. The output engine already has `Target.HasInterface`. | One pointer test per datagram, and one comparison per datagram that names its destination. |
| 7 | Interface event kinds `NET_INTERFACE_EVENT_LINK_UP` and `NET_INTERFACE_EVENT_LINK_DOWN`, raised from `__UpdateBindingState` when "adapter running with carrier" changes. The client starts `INIT` or the check of its lease on `LINK_UP`, and on `LINK_DOWN` stops retransmitting and keeps a lease. | No module hears of a carrier or adapter state change. protocol-module-design.md expected these kinds to come with DHCP. | One read of the interface entry per lifecycle event, none per packet. |
| 8 | DHCP as the configuration source of production images, chosen in `runtime.c` (section 5). | Production has no configuration source today. | None. |
| 9 | Test only: `--mutation-check` in `testing/net/core_test.py`, and a DHCP server in Python for the QEMU runners. | Neither exists for the netd suites. | None. |

No new thread, lock, queue, mask, operation type, request mode, record type
of an existing table, error code or layer. Two counters are added: the
`Broadcasts` of ARP and the `EchoToBroadcast` of ICMP.

## 4. Changes outside services/netd

| File | Change |
| --- | --- |
| `testing/net/dhcp_test.c` | New host suite (section 6). |
| `testing/net/core_test.py` | The suite and its sources, the include row of `dhcp`, and `--mutation-check`. |
| `testing/net/ipv4_test.c`, `udp_test.c`, `output_test.c`, `inet_test.c`, `interface_route_test.c` | The stack changes of section 2. `ipv4_test.c` now expects 255.255.255.255 to reach ICMP and get no reply, instead of a `NOT_LOCAL` drop. |
| `testing/net/stack_lifecycle_test.c` | `LINK_UP` and `LINK_DOWN`. |
| `testing/net/dhcp_boot.py`, `testing/net/dhcp_server.py` | The QEMU runner, and the server that it shares with the two runners below. |
| `BUILDING.md` | "DHCP on QEMU", and the static option text. |
| `testing/net/ping_boot.py`, `udp_boot.py`, `udp_guest.c`, the deleted static test module | Last phase: the runners answer DHCP first, and the static option goes. |

Nothing changes in the kernel, libos, libc, libds or the contracts.

## 5. Which interfaces, and the end of the static test option

The client runs on every interface of kind `NET_INTERFACE_KIND_ADAPTER` with
Ethernet framing, from its `ADDED` event. Loopback never runs it. There is no
setting per interface, since netd has no configuration file for interfaces.
Every normal image, RPi4b and CM5 included, runs DHCP on its Ethernet ports.
Without a server it sends a DISCOVER every 64 s or so and does nothing else.

`NetProtocolsAdd` stays as it is, so the protocol suites do not see the
client. A new `NetProtocolsAddDhcp(core, modules)` in protocols.c keeps its
limits next to the others, and `__AddModules` in `runtime.c` always calls
it. Until phase B4 a test-only option gave the first interface a fixed
address instead, for the ping and UDP runners. Those runners now give the
guest 10.0.2.15/24 through `dhcp_server.py`, and the option is gone.

## 6. Tests

`testing/net/dhcp_test.c` builds the stack with an adapter model like the
one of `udp_test.c`, for two devices, the protocols of `NetProtocolsAdd` and
a client from `NetDhcpAdd`, and plays the server with frames it writes
itself. The clock is the fixture's, and the random source of the client
returns a value the test sets, so every transaction ID and delay is known.
`NetProtocolsAddDhcp` is checked on its own, since it uses the random source
of production.

- `ADDED`: the interface is up and has the broadcast route. After the start
  delay, a DISCOVER with every byte checked: Ethernet broadcast, 0.0.0.0 to
  255.255.255.255, UDP 68 to 67 with a right checksum, op, htype, hlen, xid,
  BROADCAST flag, chaddr, cookie, options 53 and 55, padding to 300 bytes.
- The backoff (4, 8, 16, 32, 64, 64 s with the jitter of the random source),
  and the same xid on every retransmission.
- OFFER: REQUEST with 50 and 54. Ignored: a wrong xid, chaddr, op or cookie,
  a missing type or server, an option that runs past the end, a reply on the
  other interface, an OFFER outside `SELECTING`. Each is counted.
- ACK: the address with prefix and lifetimes, the subnet and default routes,
  an ARP reply and an echo reply for the address. Unicast to an address that
  is not assigned yet is still dropped.
- T1: unicast REQUEST from the leased address after ARP for the server. T2:
  broadcast from the leased address. Both followed by an ACK. NAK in
  `REQUESTING`, `RENEWING` and `REBINDING`, the end of a lease, and a changed
  address in a renewal.
- `REMOVED` cancels the timer. `DETACHED` and `ATTACHED` keep the lease. Two
  interfaces run apart. `LINK_UP` and `LINK_DOWN`.
- The check after a link change: every answer, no answer, the link lost again in
  each state, the end of the old lease, and a link that goes up and down. Its
  messages leave from 0.0.0.0 with the old address installed.
- Stack: no ICMP for a broadcast to a closed port, no echo reply to a
  broadcast, a broadcast from a socket that names no interface is refused, and
  the default route does not catch 255.255.255.255.
- Shutdown with a timer pending leaves the stack idle.

Mutations for `--mutation-check`: no BROADCAST flag, no jitter, xid not
checked, chaddr not checked, T1 from the receipt of the ACK, no default
route, lease not removed at its end, NAK ignored in `RENEWING`, the
unspecified source allowed without a pin, the broadcast accepted on an
interface that is down, ICMP answering a broadcast echo.

`testing/net/dhcp_boot.py` runs a normal image (option off) in QEMU, with the
same link as `ping_boot.py`, on amd64 and generic arm64. The runner is the
server, 10.0.2.2. It lets the first DISCOVER pass and checks that the second
comes 3 to 5 s later. It offers 10.0.2.15/24, router 10.0.2.2, lease 30 s,
T1 8 s, T2 16 s, then checks ARP and ping, and a ping from an address off the
link whose reply must go to the router's MAC. It ignores the renewal at T1,
answers the broadcast at T2, sends NAK to the next renewal (the guest stops
answering ARP and sends a DISCOVER), and finally lets a 10 s lease run out.
It fails on a crash string on the serial console, like `ping_boot.py`.

## 7. Decisions

The owner decided these on 2026-12-02.

1. The test-only static address option goes in the last phase, after the
   DHCP runs in QEMU pass. `ping_boot.py` and `udp_boot.py` then answer DHCP
   through `dhcp_server.py`, and the static module and its hook in
   `runtime.c` go. Done in phase B4.
2. The link events (number 7) are built. There is no polling fallback.
3. The start delay is random, up to 1 s.
4. Up to three DNS servers (option 6) are kept in the record, readable with
   `NetDhcpGetInterface`, and logged. No resolver reads them yet.
5. Address conflict detection (RFC 5227 probes and DHCPDECLINE) comes later.
6. No DHCPRELEASE is sent. A removed interface cannot send, and `Quiesce`
   must not start new work. The server lets the lease run out.
7. Applications may not send to 255.255.255.255 without `SO_BROADCAST`. Such a
   send, and a connect to it, is refused with `OS_EPERMISSIONS` (EACCES).
   `NetUdpSocketSendBytesOn`, which the client alone uses, may always send
   there. The refusal now sits in output selection, see
   [broadcast-design.md](broadcast-design.md).
