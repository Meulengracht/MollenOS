# SO_BROADCAST and directed broadcast

[Documentation index](README.md)

Status: implemented. The owner approved items 1 to 3 (the domain SetOption
op, the UDP broadcast flag `NetUdpSocketSetBroadcast` and the atomic option
of the Internet socket layer) and mechanisms A to E below, and moved the
limited broadcast refusal of B1 from UDP into selection. This is a note of
its own, since it is about sockets and the IPv4 path rather than DHCP. The
limited broadcast support it builds on is in
[dhcp-client-design.md](dhcp-client-design.md), section 2.

## What was checked in the sources

- `SO_BROADCAST` is 0x0020 and `SOL_SOCKET` is 0xffff in the C library.
  `__InternetGetOption` in [internet.c](../sockets/domains/internet.c) only
  knows `SO_ERROR`. `SetSocketOptionImpl` returns `OS_ENOTSUPPORTED`.
- A send is not answered by netd: the client writes the pipe and `sendto`
  returns. A refused datagram leaves its error for `SO_ERROR` (see
  [inet-sockets-design.md](inet-sockets-design.md)). Only `connect` returns
  the refusal to the caller.
- `NetAddressIsUnicast` calls 10.0.2.255 unicast. So today a datagram to it
  goes through the route of 10.0.2.0/24, ARP asks for 10.0.2.255, gets no
  answer, and the datagram fails with `OS_EHOSTUNREACHABLE`. On receive,
  IPv4 drops it as `NOT_LOCAL`. ICMP would answer an echo request to it and
  send port unreachable for it, since both check `NetAddressIsUnicast`.
- Nothing before output selection knows the prefix of the source, so UDP
  cannot tell a directed broadcast from a unicast address.

## Sending

Decided once per selection, in `NetOutputSelectChoice`, from the chosen
source address and its prefix. No table query. After the source is chosen,
`__DeliveryOf` sets a new field `Delivery` (`enum NetOutputDelivery`) on the
choice:

- `LIMITED_BROADCAST` for 255.255.255.255.
- `DIRECTED_BROADCAST` when the path has no next hop, the source prefix is 30
  or shorter (RFC 3021: /31 and /32 have no directed broadcast), and the
  destination has the network bits of the source and every host bit set.
  `NetAddressIsDirectedBroadcast` in [netaddr.h](../stack/base/types/netaddr.h)
  makes that test, for selection and for the address table alike.
- `UNICAST` otherwise, which includes every destination behind a gateway. A
  router decides about those.

That is a family test, a 4-byte compare, one test of `HasNextHop`, one of the
prefix and a masked 32-bit compare: under ten integer operations per
selection, on values that are already loaded.

The refusal moves to the same place. `NetOutputTarget_t` gets `Broadcast`
(`DENIED` by default, `ALLOWED`). Selection returns `OS_EPERMISSIONS` for a
broadcast choice whose target is `DENIED`, before it writes the choice. A
pinned limited broadcast from 0.0.0.0 needs `ALLOWED` too, whether it falls back
to that source or requires it (`UnspecifiedSource`, see
[dhcp-client-design.md](dhcp-client-design.md)). Since UDP connect
uses `NetOutputQueryChoice`, the same rule covers connect. UDP sets
`ALLOWED` for a pinned send and for a socket whose flag is `ALLOWED`. The
limited broadcast check of B1 in `__GetDestination` is removed, so the rule
lives in one place. ICMP leaves `DENIED`, so it can never answer to a
broadcast source.

The ARP resolver learns it from the engine. In `__ResolveNeighbor` a choice
whose `Delivery` is not `UNICAST` asks the resolver for 255.255.255.255,
which means every host on the link, and the B1 branch of ARP returns the
Ethernet broadcast address. One compare per attempt. ARP itself is not
changed. (2026-12-23: `NetOutputSend` reads the neighbor cache itself. It gives a
choice that is not `UNICAST` the Ethernet broadcast address and does not ask the
cache. The resolver is gone.)

## Receiving

`__IsForThisHost` keeps its order. Only after `NetAddressTableIsAssignedTo`
said no and the limited broadcast test failed, it asks a new
`NetAddressTableIsDirectedBroadcast(table, address, interface, now)`. That
walks the table array once for a usable IPv4 address of the arrival
interface, with a prefix of 30 or shorter, whose directed broadcast is the
destination. A frame for this host pays nothing. A frame for nobody here
already costs one walk and pays a second.

The protocols above must know that a packet was a broadcast, without testing
the address again. `NetIpv4Header_t` gets `Delivery` (`UNICAST` or
`BROADCAST`). `__ReadHeader` zeroes the header already, so only the
broadcast branch stores it. ICMP answers an echo request only when
`Delivery` is `UNICAST`, and holds an error back when `Delivery` is not
`UNICAST` or the destination is not unicast (multicast). UDP delivers both
kinds to wildcard sockets, as it does today.

## New mechanisms beyond items 1 to 3

| # | Mechanism | Why | Cost per packet |
| --- | --- | --- | --- |
| A | `Delivery` on `NetOutputChoice_t`, set by `__BroadcastOf` in selection | Only selection knows the source prefix | Under ten integer operations per selection |
| B | `Broadcast` (`DENIED`, `ALLOWED`) on `NetOutputTarget_t`, and the refusal in selection | UDP cannot see a directed broadcast before selection | One compare per selection. UDP drops its own compare |
| C | The engine asks the resolver for 255.255.255.255 for a broadcast choice | ARP must not ask for 10.0.2.255 | One compare per attempt |
| D | `NetAddressTableIsDirectedBroadcast` | Receive must know the prefixes of the arrival interface | None for frames to this host. One table walk for other frames |
| E | `Delivery` on `NetIpv4Header_t`, read by ICMP | ICMP must not answer a directed broadcast | None. Stored only on the broadcast path |

No new error code, lock, queue or thread.

## Tests

- `output_test`: `Delivery` for unicast, limited, directed, /31, /32, a
  destination behind a gateway, and a second subnet on one interface.
  Refusal without `ALLOWED`, and `NetOutputQueryChoice`.
- `interface_route_test`: `NetAddressTableIsDirectedBroadcast` with prefixes
  8, 24, 30, 31 and 32, an address of another interface, and one that is no
  longer valid.
- `udp_test`: `NetUdpSocketSetBroadcast`. Sends to 255.255.255.255 and to
  10.0.0.255: refused, then sent to the Ethernet broadcast address without
  ARP. Connect the same way. A pinned send still works. Receive on a
  wildcard socket, not on a socket bound to 10.0.0.1, no port unreachable.
- `ipv4_test`: no echo reply to 10.0.0.255, and 10.0.0.255 on an interface
  with 10.0.0.1/31 is dropped as `NOT_LOCAL`.
- `inet_test`: `NetInetSocketSetBroadcast` from another thread, copied to UDP
  before a send and a connect, and `SO_ERROR` gives `OS_EPERMISSIONS`.
- `socket_manager_test`: SetOption dispatch, the local domain still refuses
  it, `SO_BROADCAST` get and set, and a short option value refused.
- A mutation for each check, in `core_test.py` and `socket_manager_test.py`.

QEMU: yes, extend `udp_guest.c` and `udp_boot.py`. Without `SO_BROADCAST`
the guest sends to 255.255.255.255:9001 and 10.0.2.255:9001, and each send
leaves `EACCES` in `SO_ERROR`, which the guest polls for up to a second. The
runner sees neither datagram. The guest then sets `SO_BROADCAST`, reads it
back with getsockopt, and sends both again. The runner checks two broadcast
frames from 10.0.2.15 to `ff:ff:ff:ff:ff:ff`, with the right ports and
checksums.

## Questions for the owner

1. Approve A to E. Recommendation: yes. Without A to C a directed broadcast
   cannot be refused or sent, and without D and E it cannot be received
   safely.
2. Move the limited broadcast refusal of B1 from UDP into selection (with B).
   Recommendation: yes, so one rule covers both kinds and connect.
