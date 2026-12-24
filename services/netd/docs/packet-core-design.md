# Packet core design

Status: first implementation stage of the
[IPv4 and IPv6 stack](ip-stack.md), implemented in the `types`, `util`,
`packet`, `link`, `tables`, `output`, `bridge` and `core`
directories of `services/netd/stack`. See
[Implementation status](#implementation-status) for where the code differs from
this text and what is still unverified. The stage also had a socket operation
engine in `operations`, which was removed on 2026-12-23. The packet layer
supplies storage, checked byte access, construction, checksums and bounded work processing. It
also establishes the interface, timer and adapter boundaries needed by later
protocol code. The first stage does not answer ARP, IP, UDP or TCP traffic.

A packet is a view of bytes. Its storage has a separate lifetime, so two packet
views can refer to the same immutable payload while carrying different headers
or lengths. Only explicit copy operations copy payload. One stack worker changes
packet metadata and storage reference counts, and adapter hooks communicate
with that worker through preallocated records.

## Implementation boundary

Keep the byte-processing code independent of Gracht, SHM mapping, DMA and thread
creation. It uses C11, fixed-width integers and Vali's error types. Allocate its
tables and storage pools during setup. Normal packet processing takes entries
from those pools without calling the general-purpose allocator.

| Files | Responsibility |
| --- | --- |
| `services/netd/stack/base/packet/packet.h`, `packet.c`, `context.c`, `builder.c`, `metadata.c`, `packet-private.h` | Packet identities, views, construction and invariants. |
| `services/netd/stack/base/packet/storage.h`, `storage.c` | Fixed pools, external storage records, reference counts and deferred returns. |
| `services/netd/stack/base/packet/checksum.h`, `checksum.c` | Streaming Internet checksum and explicit IPv4/IPv6 pseudo-header helpers. |
| `services/netd/stack/base/types/ifref.h`, `linkdefs.h` | Interface and binding reference values, and the link framing, the hardware address size and the Ethernet header size. Packets carry the binding reference and the framing. |
| `services/netd/stack/routing/tables/interface.h`, `interface.c` | The interface table, adapter bindings and administrative state. |
| `services/netd/stack/base/types/netaddr.h`, `netaddr.c` | IPv4 and IPv6 address values with their validity, scope and zone rules. |
| `services/netd/stack/routing/tables/route.h`, `route.c` | Initial static route lookup and path selection. |
| `services/netd/stack/base/util/nettime.h` | The "no deadline" time value. |
| `services/netd/stack/base/util/slot.h`, `slot.c` | The "no slot" value, the generation rules that every table of records shares, and the slot table, which holds the records and their slots for the interface table, the address table, the neighbor cache and the timer queue. The packet descriptors and the storage records keep their own generations and use the free list, which the slot table is built on too. |
| `services/netd/stack/base/util/indexlist.h`, `indexlist.c` | Lists of record indices, used by the port tables of the transports and the return list of external storage. |
| `librt/libddk/include/ddk/byteorder.h` | Reading and writing 16-bit and 32-bit numbers in network byte order. The drivers use the same helpers, so the header is part of the DDK. |
| `services/netd/stack/base/util/gate.h` | A count of the threads inside an object plus a closed bit, used by shutdown. |
| `services/netd/stack/base/util/timer.h`, `timer.c` | Fixed-capacity deadline heap with cancellation. |
| `services/netd/stack/base/util/scheduler.h`, `scheduler.c` | Bounded ready queues, quotas and deterministic work selection. |
| `services/netd/stack/wire/link/ethernet.c` | Ethernet header validation, dispatch to later protocol modules, and building the Ethernet frames that the protocols send. |
| `services/netd/stack/wire/bridge/bridge.c`, `ports.c`, `rx.c`, `tx.c`, `tx-results.c`, `bridge-private.h` | Bridge to the existing `NetworkAdapterRegistry*` interfaces and hooks, split by port events, receive, transmit records with their frames, and transmit results. |
| `services/netd/stack/core/core.c`, `pass.c`, `ingress.c`, `lifecycle.c`, `command-handlers.c`, `modules.c`, `core-private.h` | Worker orchestration: the stack object, the pass and its work sources, receive, interface reconciliation, commands and protocol modules. |
| `services/netd/runtime/runtime.c`, `worker.c`, `config.c`, `adapters.c`, `runtime-private.h` | Starting and stopping the worker thread, its loop with the monotonic clock, OS waits and notifications, the fixed limits, the bridge backend on the adapter registry and the work source for driver messages. |
| `testing/net/` | Production-code host tests, fault injection and fuzz entry points. |

The names and API operations below are proposed local interfaces. They introduce
no wire ABI. Public declarations use `__EXTERN`, SAL annotations and the function
layout in [GUIDELINES.md](../../../GUIDELINES.md). Keep file-local helpers private
with the `__` prefix, and document every operation's failure and lifetime rules.

## Objects and identities

| Type | Contents and constraints |
| --- | --- |
| `NetPacketContext_t` | One worker's descriptor table, storage table, pools, resource limits and pending storage-return list. Other workers cannot modify it. |
| `NetPacketRef_t` | Context ID, descriptor slot and a 64-bit generation. Zero is invalid. A successful consuming operation clears the caller's reference. |
| `NetPacket_t` | Private descriptor containing state, total length, a bounded array of slices and packet metadata. The descriptor itself has one active user. |
| `NetPacketSlice_t` | Storage slot and generation, byte offset and byte length. Offsets select bytes within that storage record. |
| `NetStorage_t` | Private record containing CPU address, capacity, initialized range, access mode, reference count, block pool or external-return key, and state. |
| `NetPacketMetadata_t` | Input binding reference, optional receive timestamp, framing type and independently valid layer ranges. It contains no socket or DMA pointer. |
| `NetInterfaceRef_t` | Interface table slot and generation. It identifies one logical interface, which keeps its configuration and routes when its driver is replaced. |
| `NetBindingRef_t` | A logical interface reference plus the binding generation. It identifies one attachment of an adapter instance, and is stale after a detach or a replacement. |

Packet and storage slot generations never wrap. Exhausting a generation retires
that slot. Context IDs are not reused within the process, which prevents an old
reference from matching a later worker context. Refcounts are checked before
incrementing. Ordinary reads resolve a packet once, then walk its bounded slice
array without a table lookup for each byte.

Use 32-bit lengths and offsets, with checked conversions to `size_t`. Keep
allocation-size calculations separate and reject overflow before allocating.
An initial internal limit of eight slices and 128 KiB per packet leaves room for
normal IPv4 and IPv6 datagrams. These are configurable storage bounds, not IP
protocol limits. IP modules enforce their own length rules.

Do not represent a reassembly queue or a TCP stream as one ever-growing packet.
Those modules keep bounded collections of packet ranges. If a completed datagram
needs too many slices, they request an explicit compact copy within their memory
budget. Exhausting a slice limit is a resource result, not evidence that the
received IP datagram is malformed.

### Invariants

The sum of slice lengths equals packet length. Every slice has positive length,
and `Offset <= Capacity` plus `Length <= Capacity - Offset`. Each slice also fits
within the storage record's initialized range. A zero-length packet has no slices.
Total length must fit both the configured packet limit and its integer
representation. Reserved capacity is never readable packet data.

Each slice contributes one storage reference. Two slices referring to one storage
record contribute two references, even if their ranges overlap. This costs at
most eight checked increments per clone and makes release accounting explicit.
Adjacent slices of the same storage may be combined only when their ranges are
contiguous and the reference count is adjusted with the descriptor change.

A packet descriptor may be in one queue or in use by one handler. Copying its
reference value does not create another packet. Use `NetPacketCloneRange` to
create an independent descriptor. Internal queue insertion clears the source
reference only after insertion succeeds, and failed insertion leaves it usable.

The core supports three descriptor states: `BUILDING`, `SEALED` and `FREE`.
Only a builder can change bytes or slice layout. Sealed packet views are immutable
and may be cloned. Parsing metadata can be filled in by the worker without
changing the sealed byte stream. A clone has its own parsing metadata.

Storage uses `FREE`, `WRITABLE`, `READ_ONLY`, `RETURN_PENDING`, `RETURNING` and
`RETURN_FAILED`. Internal storage returns to its pool after the last slice
disappears. External storage enters `RETURN_PENDING` and stays allocated until
its backend confirms release.

## Storage and construction

Start with configurable block pools of fixed-size blocks. Suggested host-test
and development pools are 256-byte header blocks, 2 KiB frame blocks and 16 KiB
blocks for larger packet ranges. Pool counts come from the memory budget. No
block pool may silently fall back to heap allocation on the receive path.

For an internal allocation, account for the whole block capacity. External RX
storage is already charged to the adapter pool, so the core charges its wrapper
and a held-packet credit without counting the same bytes as a new allocation.
Clones consume descriptor credits and extend storage lifetime. Copy operations
consume new byte credits. The storage charge remains until the last reference
and any external return have completed. Keep these counters separate for diagnostics.

An external RX record exposes exactly the completed packet's bytes as read-only
storage. It exposes neither the rest of its slot nor driver-private headroom.
The bridge keeps the original adapter token and gives the core an opaque return
key. No protocol code handles `NetAdapterPacketIdentity_t` directly.

| Proposed operation | Contract |
| --- | --- |
| `NetPacketCreate` | Reserve an empty builder descriptor and record its requested initial headroom. The first append/prepend allocates storage from the pools. Failure produces no live output. `NetPacketCreateWithClass` does the same for a control builder (see the control reserve row). |
| `NetPacketImport` | Make a sealed packet over a nonempty registered external read-only range. Accept responsibility for the external return key only on success. |
| `NetPacketAppendCopy` | Append initialized bytes to a builder. Check limits and storage before changing the packet. |
| `NetPacketPrependCopy` | Add initialized header bytes using available headroom or a new header slice. Existing payload bytes stay in place. |
| `NetPacketWrite` | Change a checked range in a builder only if every affected storage record is writable and unshared. Check the full range before the first write. |
| `NetPacketSeal` | Validate the descriptor and make bytes/layout immutable. Sealing establishes structural validity, not protocol or checksum validity. |
| `NetPacketCloneRange` | Create a sealed view of a checked subrange, without copying payload. The original remains valid. |
| `NetPacketCopyRange` | Copy a range into a new private builder. The caller can change it and seal it. |
| `NetPacketCheckCopy` | Check that a sealed range can be copied into a target memory region without overlapping packet storage, before reserving ring-buffer space. |
| `NetPacketCopyTo` | Copy a sealed range into a caller-supplied writable destination of checked capacity. This supports ABI 2 frame construction and socket pipe spans. |
| `NetPacketRelease` | Validate and clear the packet reference, release its slices and return its descriptor. External storage cleanup may remain pending. |

For constructors, the output reference must initially be invalid. Return it
invalid on failure, leaving source packets unchanged. Allocation, reference-count
and slice-capacity checks happen before publication. If preparation fails, undo
only the resources reserved by that attempt and check each cleanup result.

Release first checks every slice identity and its reference count before changing
anything, including the combined decrement for repeated slices. Reject a stale
packet reference without changing the context. An inconsistent internal slice
or count leaves the packet unchanged and faults the affected context. A valid
release cannot fail for lack of cleanup queue space.

A builder holds only bytes that were copied into it. Slices are shared by
cloning a sealed packet, and changing shared bytes requires an explicit copy.
There is no automatic copy-on-write path whose cost appears during a header edit.

The copy input and destination contracts must define overlap. Within the core,
use range-aware packet operations for packet-to-packet work. Raw copy arguments
must not alias packet storage unless that operation explicitly supports overlap.
Prepending header bytes copies them before publishing a new readable range.

Only initialized bytes become part of a packet. Reserve-only operations expose
no readable bytes or writable raw pointer. A later direct-write API would need
an explicit commit contract and checks against stale views. For the first
implementation, checked copies and small scalar writes are sufficient.

An empty builder holds no storage records. Its requested headroom is a layout
setting applied when the first storage block is selected, and it counts against
that block's capacity. Sealing a builder freezes its private byte storage, and
no API unseals it.

### Example of shared payload storage

```mermaid
flowchart LR
    DATA[Sealed TCP payload view] --> PAYLOAD[Immutable payload storage]
    FRAME[Sealed Ethernet and IP frame view] --> HEADER[Private header storage]
    FRAME --> PAYLOAD
    FRAME --> TX[Copy to ABI 2 adapter slot]
```

Dropping the frame view after copying it into a TX slot removes that view's
references. The TCP payload view keeps the bytes available for retransmission.
The adapter slot has its own lifetime and can finish independently. This example
describes how later TCP code uses the core, not a TCP implementation in stage 1.

## Checked access and parsing

A header with a fixed layout is copied out once with `NetPacketCopyTo`, and
its fields are read at named offsets with the DDK byte-order helpers. The
Ethernet, ARP, IPv4 and ICMP code does this. Parts whose layout is not fixed,
such as options, are copied out the same way and read from the copy.

`NetPacketCopyTo` copies a checked range into private scratch storage. The whole
range is checked before the first byte is copied, also when it crosses a slice
boundary.

Decode headers through byte accessors or copy small fixed parts into scratch
storage. Never cast a packet pointer to an IPv4, IPv6 or TCP structure. A 14-byte
Ethernet header already places the next header at an inconvenient alignment on
some architectures, and a header can cross two slices.

Layer metadata records an offset, length and validity flag for each established
range. An EtherType is a dispatch value, not proof of a valid IP header. Parsing
IPv4 or IPv6 later establishes the network range, and parsing transport establishes
the transport range. Keep checksum results separate, with their checked range
and protocol context. ABI 2 RX starts with checksum verdict `UNKNOWN`.

A full clone may preserve metadata tied to unchanged bytes and the same interface
context. A subrange clone clears layer offsets and checksum results unless the
caller explicitly rebuilds them for its new byte origin. Copies returned as
builders also clear that metadata. Keep the origin of the input separately.

The first Ethernet decoder accepts an untagged Ethernet II header of at least
14 bytes and returns copied MAC addresses, EtherType and the remaining range.
Keep trailing bytes in that payload range. A later IP parser uses its validated
IP length to exclude padding.
Drop unsupported 802.3 length framing with a distinct reason. Recognize VLAN
EtherTypes as unsupported at this stage, because ABI 2 frame sizing does not yet
define the extra tag bytes. Later tag parsing must have a bounded depth.

Until an IP or ARP handler is registered, count and drop those EtherTypes through
the same dispatch and release path used for other unsupported protocols. Test
handlers can inspect packets but cannot turn this milestone into an IP service.

## Internet checksum

Use a streaming accumulator with an end-around-carry sum, a pending high byte
and a flag indicating whether that byte is present. An odd final byte in one
slice pairs with the first byte of the next slice. Add zero padding only when
finishing the entire checksum range. Folding each slice as an independent padded
message would produce incorrect checksums.

`NetChecksumAddBytes` and `NetChecksumAddPacket` extend the same accumulator.
`NetChecksumFinish` returns a host-order 16-bit checksum without changing the
accumulator, and the caller writes it in network byte order. Generation uses a
zeroed checksum field. Verification includes the received checksum field and
accepts a folded sum of `0xffff`. These rules follow
[RFC 1071](https://www.rfc-editor.org/rfc/rfc1071.html).

Checksum generation must also work before sealing. `NetChecksumAddPacket` can
read initialized builder bytes synchronously through a private span iterator.
It exposes no pointer, invokes no callback and cannot yield while traversing.
The caller can then write the computed header field and seal the builder.
Validate the entire input range before modifying the checksum accumulator.

Fold often enough that the accumulator cannot overflow for any supported input
length. The first implementation uses a portable scalar loop with no unaligned
loads or reads beyond a span. Architecture-specific loops can follow after they
match the reference implementation for every alignment and split position.

The IPv4 pseudo-header helper accepts source/destination bytes, protocol and a
checked 16-bit transport length. Its IPv6 counterpart accepts 16-byte addresses,
upper-layer protocol and a 32-bit upper-layer length. Callers supply already
validated protocol values. IPv6 extension bytes are not automatically part of
the upper-layer length, as specified in
[RFC 8200](https://www.rfc-editor.org/rfc/rfc8200.html#section-8.1).

The arithmetic helper does not decide whether a checksum is optional or rewrite
a computed zero. UDP's protocol module converts computed zero to `0xffff` and
handles an absent IPv4 UDP checksum. The initial IPv6 UDP implementation rejects
an absent checksum. See [RFC 768](https://www.rfc-editor.org/rfc/rfc768.html) and
[RFC 8200](https://www.rfc-editor.org/rfc/rfc8200.html#section-8.1).

## Adapter receive bridge

The existing [RX API](../adapters/session/rx.c) offers either a pool packet or an adapter
copy packet through `ReceivePacket`. Both have one eventual release obligation.
Their storage remains readable through adapter stop and close until release.
The hook executes with the registry lock held, so it cannot invoke a
`NetworkAdapterRegistry*` operation.

Preallocate RX records and two bounded queues per bridge input: records ready
for the stack worker, and free records returned to the hook side. A record
holds the original token, interface instance, device/port and return state. The
record remains reserved through parsing, shared views and deferred release.

The hook side is one logical producer under the existing adapter lock.
The stack worker is the consumer. Publication uses release/acquire ordering on
32-bit queue indices, with capacity below half the index range and tested modular
distance checks. Keep the counters on separate cache lines. A future adapter
with parallel queue hooks needs one queue pair per producer or a different
queue implementation. It cannot simply share this producer index.

The receive flow is:

1. Verify that the bridge accepts the reported interface instance and obtain a
   free RX record. If none is available, return `false` without taking the token.
2. Store the offered token once, publish the record to the ready queue and return
   `true`. Ready-queue capacity covers all RX records, so publishing a reserved
   record cannot fail. Notification failure does not undo publication.
3. The worker imports the bytes as external read-only storage and creates a
   sealed packet. If core descriptor or storage credits are unavailable, it
   schedules the original record for return without creating a packet.
4. The Ethernet decoder and later protocol handlers process the sealed view.
   Long waits first copy needed bytes into protocol-budgeted storage, then
   release the adapter-backed view.
5. The last slice reference schedules an external return. The worker calls
   `NetworkAdapterRegistryRxRelease` outside all hook and bridge queue locks.
6. On success, clear the record and publish it to the free queue. On failure,
   preserve the token and record for retry or fault handling.

A frame that `ReceivePacket` declines is dropped by the adapter, which counts
the drop and gives the buffer back to the driver. Core counters add the reason for refusing
admission without being summed as a second dropped frame.

Core release never calls the adapter. A storage record contains its own pending
return link, so the last reference cannot fail because a separate cleanup queue
is full. `NetStorageNextReturn` selects pending work, and
`NetStorageCompleteReturn` frees the storage wrapper only after backend success.
Failures keep a resource charge and an actionable record.

Retry only errors documented as temporary, with a deadline and bounded attempts
per worker pass. An unknown token or generation mismatch is an invariant failure:
fault that interface's bridge, keep the ambiguous record and stop new admission.
Do not treat `OS_ENOENT` as successful cleanup. Keep the release error visible
even if the packet was already dropped for another reason.

## Adapter transmit bridge

This section is the first design of the transmit path, with a sealed frame
that waits in an egress queue and is copied into the adapter slot later. The
code no longer works this way. A frame is written straight into its adapter
slot, see the "Frames in adapter slots" row under Implementation status and
the [direct transmit build design](tx-direct-build-design.md). What still
holds here is the handling of cookies, results and failed cancels.

`NetBridgeTxEnqueue` accepts a sealed frame, interface reference and the completion
of the caller: a function, its context and a cookie. It reserves a TX record and
completion capacity, then consumes the packet
reference into the egress queue. `OS_EOK` means that netd accepted the work locally.
Failure leaves the packet with the caller and produces no later TX result.

TX records have their own nonrepeating driver cookies. Encode or map the cookie
to a fixed record and generation, validating the complete value and device/port
in the hook. The application's cookie is stored separately and never used as an
unchecked table index. Size generation fields for the configured record count,
and stop admission before any identity wraps.

The worker performs these steps when a frame can run:

1. Validate the binding and current transmit limits. A frame whose binding was
   detached or replaced is refused. Frames must fit the effective MTU plus
   supported link framing.
2. Call `NetworkAdapterRegistryTxAcquire`. If capacity is temporarily exhausted,
   leave the request queued and service other work. Link-down and permanent
   errors follow the request's bounded retry/error policy.
3. Copy packet slices directly into the acquired frame area with
   `NetPacketCopyTo`. Capacity excludes driver-private headroom and tailroom.
4. Publish the TX record's immutable hook identity before calling
   `NetworkAdapterRegistryTxSubmit`. The result record must already exist
   because a hook can run as soon as the wrapper releases the adapter lock.
5. On submission success, stop using the adapter token and release the source
   packet. The adapter manages the frame from this point onward.
6. On submission failure, the acquired token remains live. Call cancel and check
   its result independently. Failed cancellation keeps the token in a cleanup
   record and prevents record reuse.
7. The `Transmitted` hook writes the terminal status into the reserved record
   and publishes it for the worker. The worker delivers one TX result and returns
   the record only after result consumption and any required cleanup.

Keep submission progress and hook readiness separate. A hook may publish
a result before the submitting thread resumes, and that thread must not overwrite
it by setting a generic submitted state. Use an acquire/release publication flag
or a dedicated completion queue with capacity reserved per TX record.

A completion queue has room for every admitted TX record, so RX saturation cannot
drop a TX result. Repeated or stale results are rejected without releasing a
record twice. An unexpected hook after submission returned failure faults
the bridge instead of guessing which side still uses the slot. So does a
submission that fails after its result has arrived. The worker changes the
phase to failed and reads the result flag in one atomic step, so the two
orders cannot both be missed. The registry stores the cookie only when the
submission succeeds, so it never does either.

Queued cancellation reports one cancelled TX result. After adapter submission,
the bridge must wait for the adapter's terminal result or a confirmed stop. A
timeout can report failure to a higher layer only under a contract that preserves
all storage still in use. It cannot recycle an uncertain device buffer.

This first path makes one explicit copy from core storage to the ABI 2 TX slot.
It requires neither a contiguous temporary frame nor changes to the wire
contract. A later direct TX builder can use `NetworkAdapterRegistryTxAcquire`
earlier when route, neighbor and frame size are already known. That optimization
needs a separate builder rule forbidding clones or continued CPU access after
submission. Scatter/gather requires the future adapter contract described in the
stack design.

## Interfaces and static routes

An interface entry separates administrative state, adapter state and physical
carrier. It contains its generation, device/port binding, adapter-instance identity,
run, effective MTU, configured MAC, framing and enabled receive filters. A driver
replacement gets a new instance identity even if it has the same device UUID and
port. Every queued RX/TX item captures the instance it belongs to.

Two local adapter additions are prerequisites for this bridge. Expose the
effective configured MTU and a nonrepeating adapter-instance identity in the
snapshot. Also provide an ordered state hook that publishes those values
and state changes before packet hooks for the new instance. Packet hooks
must identify that instance directly or refer to an immutable binding published
under the same registry lock. Do not infer it from `(device, port)` alone.

The current [snapshot](../adapters/session/session.h) includes `Info` and `Run`, but the
selected `adapter->Mtu` is separate from `Info.current_mtu`, and run counters alone
do not identify replacement sessions. These additions affect netd's in-process
API and tests. They need no change to `ctt_netadapter` ABI 2.

Reserve lifecycle records separately from packet records. Removal disables new
admission immediately at the hook-side port entry. Old queued packets still
carry their old interface reference and are dropped/released safely. State
notifications may coalesce snapshots only if instance changes and terminal
removal cannot be hidden by a later update.

Use family-tagged addresses in network byte order. Store interface scope
explicitly for IPv6 addresses that need a zone. The initial route record holds
destination prefix/length, interface reference, optional next hop, metric and
configuration generation. Keep tables bounded and use longest-prefix match,
then metric and a deterministic tie-break. Reject routes to stale interfaces.

A linear route scan is sufficient for the first static tables. Return a value
copy of the route result, not a pointer into mutable configuration. Route lookup
does no neighbor discovery and returns no MAC address. The later ARP/ND module
resolves the next hop asynchronously. Initial source-address selection handles
explicitly configured addresses, leaving the full host policy to the next stage.

Interface and route changes arrive as worker commands. The initial worker can
replace a validated table between packet handlers without a global read lock.
Later workers receive immutable versions and acknowledge replacement before old
tables are freed. Pending TX rechecks its route/interface generation before
constructing a frame, while an acquired adapter token is always resolved through
its normal submit/cancel rules.

## Worker scheduling and timers

The first service has one stack worker plus the existing adapter worker. Only
the stack worker calls packet, route and timer mutation APIs. Adapter hooks
touch their reserved bridge records and publication indices. They do not parse
packets, invoke protocol code, take a stack mutex or allocate.

Keep RX, TX results, storage returns, lifecycle and command work in separate
bounded classes. A pass runs rounds of at most one item per ready class, in class
order, so work that restores capacity comes before the work that uses it. The
first round is exempt from the budget and reserves one item for every ready class.
Further rounds only run while the item and time limits allow it, and each class
stops at its quota. The whole pass is therefore bounded by its budget plus one item
per class, and a burst of failed releases cannot monopolize the worker. Protocol
handlers must also bound their own work.

Use the stack proposal's initial limit of 32 packets or 50 microseconds per pass
as a tuning starting point, with the next timer deadline able to shorten a pass.
If work remains, schedule another pass without sleeping. Never wait for a batch
to fill. When an adapter reports busy, retry after relevant progress or a bounded
retry timer, rather than repeatedly scanning the same blocked TX request.

`NetTimerQueue_t` is a preallocated binary min-heap. Each timer record has a stable
ID/generation, absolute monotonic deadline, event type, target ID/generation and
heap index. Insert, update and cancel are bounded by the heap size. Cancellation
removes the entry directly, so repeatedly updating one connection timer does not
leave an unbounded collection of stale entries.

Pop expired timers before dispatching their events. A handler may schedule the
same timer again after that pop. Check the target generation before using state,
and apply an event budget to timers scheduled immediately by other timers.
Clock values and budgets are supplied to deterministic core steps by the runtime
or the host test. The core performs no clock syscall itself.

Use checked 64-bit monotonic nanoseconds internally, reserving a distinct value
for no deadline. Validate conversions from OS timestamps and reject overflow.
Production requires a monotonic clock. Tests cover equal timestamps, very large
deadlines and stale events after cancellation and target destruction.

The runtime sleeps until publication or the next deadline. Use a latched OS event
and the sequence: advertise waiting, recheck all ready indices, then wait if they
remain empty. Producers publish work before inspecting wait state and signalling.
The concrete atomic ordering and event semantics must be proven by interleaving
tests before introducing conditional notification suppression.

For the first bridge, signalling once per hook is acceptable. The event may
coalesce wakeups, and the worker drains a batch. Later, reduce signals while a
worker is active using the tested wait protocol. Count and log notification errors
with rate limits, and keep a bounded recovery wait so a failed signal cannot leave
published work asleep indefinitely. Do not use that recovery interval for normal
protocol timing.

Cross-worker packet sharing is outside the first implementation. Local refcounts
are therefore ordinary checked integers. A future transfer must either copy into
the destination context or transfer the complete descriptor/storage responsibility
with an explicit return path. Merely making the count atomic does not make pools,
metadata or adapter-token release safe across workers.

## Errors and shutdown

Use `oserr_t` for API misuse, stale references, resource exhaustion and backend
failures. Proposed mappings are `OS_EINVALPARAMS` for invalid arguments,
`OS_ENOENT` for stale identity, `OS_EBUFFER` for insufficient byte/slice capacity,
`OS_EBUSY` for exhausted configured credits, `OS_EOVERFLOW` for arithmetic or
counter exhaustion, and `OS_EPERMISSIONS` for prohibited writes. Setup allocation
failure uses `OS_EOOM`.

Each kind of packet drop has its own reason code: truncated Ethernet header,
unsupported framing, unsupported EtherType, invalid protocol length, checksum
failure, stale interface or exhausted processing budget. Normal malformed
traffic increments counters. Internal consistency failures and cleanup errors
produce diagnostic records containing the interface instance, packet/storage
identity and operation.

Every fallible call is checked before the next dependent action. A primary error
and a failed cleanup are recorded separately. Once a packet reference has been
successfully released, callers must not retry that release to repair an external
storage-return failure. The pending return record handles the cleanup.

Shutdown first disables new RX/TX admission while keeping completion hooks
active. Cancel queued TX, finish current handlers, release all packet views and
request adapter stop where needed. Drain accepted TX results and external returns.
Only after those counts reach zero may the bridge detach hooks and free its pools.

`NetworkAdapterRegistrySetHooks(NULL)` takes the registry lock, which excludes
hooks already executing under that lock. It does not resolve queued records or
device work. After detachment, join the stack worker before destroying its
context. A failed driver stop or unresolved return leaves the bridge in a
visible failed shutdown state with its records intact. Time passing does not
permit a force-free.

## Testing and acceptance

Host tests compile the production core and drive it with a fake clock, bounded
test pools and explicit event ordering. Bridge tests also exercise the production
adapter core with the existing SHM mock, following
[the adapter packet runner](../../../testing/netadapter/packet_test.py). Mock
external syscalls and scheduling boundaries, not the packet implementation.

| Test group | Required cases |
| --- | --- |
| Storage and identities | Empty packets, stale references, generation/refcount exhaustion, clone/release permutations, and exactly one successful external return. Socket operations (`operation_test`, also under ThreadSanitizer, removed with the engine on 2026-12-23, `inet_test` covers the request slot that replaced it): immediate and pending completion, charges kept until the end, each limit tier, cancel and close with a full record table, cancel while Start runs, one full consumer not holding back another, client close, quiesce, and submitters racing a worker. Control reserve: data descriptors and blocks used up in every block pool, a control packet still built, sealed, cloned and sent through the bridge, and control packets stopping at their own reserve. |
| Construction | Every allocation failure point, full slice tables, insufficient headroom, failed prepend/append/write leaving inputs unchanged, and no uninitialized bytes exposed. |
| Parsing | Every header split position, unaligned input, zero-length reads, bounds at `UINT32_MAX`, and payload limits excluding Ethernet padding. |
| Checksums | Independent byte-wise oracle, every split/alignment, odd-length chunks, empty updates, carry-heavy data, pseudo-headers, computed zero left unchanged and verification with the field included. |
| RX bridge | Pool and copy tokens, full ingress queue, import failure, clone lifetime, removal while reading, notification failure and failed release preserving the token. |
| TX bridge | Busy acquire, invalid frame size, removal during build, submission failure, cancellation failure, hook before submit returns, stale/repeated hooks and completion saturation. |
| Timers and work | Fake-time expiry, cancellation/update, equal deadlines, stale targets, repeated immediate timers, busy adapters, and guaranteed progress for every work class. |
| Interfaces and routes | Driver replacement using the same device/port, effective MTU changes, longest prefix, tie-breaks, IPv6 scope and stale route references. |
| Addresses and source selection | Zones, uniqueness, lifetimes that run out without a change of the table, each source rule in order, scope limits, bound sources and stale references. |
| IP output | Joint choice of route and source, zones resolved once, neighbor and capacity waits, change of route or source while waiting, voided and final commits, charges given back once, completions that submit again, shutdown with committed requests. |
| Shutdown | Admission stopped with queued RX, pending TX, shared views and failed returns. Destruction must refuse while any storage or hook remains live. A receive hook that has passed the admission check but not taken a record yet must keep the stack from reporting idle. |
| Runtime and registry | The production registry, adapter core, bridge, worker and runtime in one program, with only the OS and the driver replaced: hook installation with state replay, receive return, transmit results, stop with a hook inside the bridge, stop with a transmit at the adapter, and a second start. |

Add property tests that reconstruct packet bytes from a simple contiguous model
after each operation. Compare the model with the copy output. Fuzz operation
sequences as well as malformed Ethernet input, checking invariants after every step. Keep release-failure records in the model so a test
cannot pass merely because it discarded an unreachable allocation.

Compile and run host tests with ASan/UBSan. Run threaded bridge publication tests
under TSan separately, plus target compilation for i386, AMD64 and AArch64. A
dedicated thread test must force hook-before-submit-return and sleep/wakeup
interleavings. A fake clock alone cannot demonstrate memory-ordering correctness.

Implement this stage in four reviewable changes: storage and packet operations,
cursors/checksums/Ethernet, deterministic interface/work/timer modules, then the
runtime and adapter bridge. Each change adds its corresponding production-code
tests under `testing/net/` and registers the runner in the host test build.

Keep the existing adapter, socket and registry regressions passing. When runtime
integration lands, perform AMD64, generic AArch64 and RPi4b QEMU boots according
to [AGENTS.md](../../../AGENTS.md) and [BUILDING.md](../../../BUILDING.md). Exercise
real receive/release and transmit/completion with a test consumer on Virtio and
the supported Ethernet test path. Existing fake and Virtio acceptance hooks need
an explicit test-mode selection so they cannot silently replace the stack bridge.

Stage 1 is complete when packet operations are bounded, malformed input cannot
escape its checked range, all accepted buffers have a traceable final release,
and boot tests exercise the production bridge without leaks or lost completions.
Record the copy count and allocation count for each path. The first version's
expected baseline is no payload copy during adapter RX import or range cloning,
and one core-to-adapter copy for TX. The packet layer and bridge perform no general
heap allocation after setup during steady-state processing. Measure allocation
and IPC costs inside the existing adapter transport separately.

## Implementation status

All four changes are in the tree: storage and packets (`stack/packet/packet.c`,
`stack/packet/storage.c`), checksums and the Ethernet decoder, the interface,
route, timer and work modules, and the runtime with the adapter bridge. Host
tests are in `testing/net/` and run with `python3 testing/net/core_test.py`.
Names and behavior that differ from the text above:

| Area | Implemented behavior |
| --- | --- |
| Extra files | `stack/util/ring.h` (single producer queue), `stack/core/command.h` and `stack/core/command-queue.h` (worker commands and their queue), `stack/operations/operation.h` (socket operations, removed on 2026-12-23), `stack/link/ethernet.h`, `stack/bridge/bridge.h`, and `stack/core/core.h` and `runtime.h`. |
| Block selection | An append takes the smallest free block that holds the rest. If that class is empty it fills the largest free block and continues, within the slice limit. A prepend takes the smallest available block that holds the header, including larger classes when the smallest fitting class is exhausted. Both respect the packet class reserve. |
| Adjacent slices | Slices of one storage record are not merged. Compacting is an explicit `NetPacketCopyRange`. |
| External returns | `NetStorageNextReturn` takes the current time. The outcome is reported with `NetStorageCompleteReturn`, `NetStorageRetryReturn` or `NetStorageFailReturn`. A return that failed waits for its retry time, and `NetStorageNextReturn` takes the oldest one that is due, so a fresh return is never held back by a failed one. |
| Adapter additions | `NetAdapterStatus_t` and a `State` callback on the adapter core, a `State` hook in `NetworkAdapterRegistryHooks_t`, `Mtu` and `InstanceId` in `NetAdapterSnapshot_t`. Installing the hooks reports the current state of every running adapter, so a late consumer knows each instance before its first packet. |
| Lifecycle queue | The bridge keeps one published record per device and port, protected by a revision that is odd while it is being written, and queues the port entry once. Device, port, instance and state are read in one snapshot that the revision protects. A burst of state changes is coalesced. Physical removal has a separate revision that survives rediscovery, so the worker removes old configuration before attaching a new device. |
| Transmit identity | The cookie is the record generation and record index. Generation, phase and the first-result flag are one atomic value (`Identity`), so a repeated result of an earlier use cannot be mistaken for a result of the current one. A record whose 32-bit generation is used up is retired. |
| Adapter identity | Every hook and every registry call on the packet path carries the instance: `ReceivePacket`, `Transmitted`, `Link`, `State`, `TxAcquire`, `TxSubmit`, `TxCancel` and `RxRelease`. The registry reports `OS_ENOENT` when the instance behind the device and port is another one. Transmit records store the instance and pass it to every adapter call, and the bridge compares it again on each hook. |
| Worker commands | Other threads never change interface, route or timer state. `NetCoreSubmit` queues a `NetCommand_t` (admin state, route and address add and remove, interface removal, or a function that runs on the worker) in a bounded queue with many producers. The worker runs it in the command class and reports the result to the completion function. Commands name the logical interface by device and port. A nonzero instance must be the adapter attached when the command runs, otherwise the command fails with `OS_ENOENT`. |
| Transmit admission | A frame is admitted by class. Data frames are limited per interface (`TxPerInterface`) and never take the `TxControlReserve` records, control frames only need a free record and are limited per interface by the reserve. With `TxPerInterface * (MaxPorts - 1) + TxControlReserve < TxRecords`, an interface that cannot send never keeps another interface from admitting a frame. The bridge does not require this, since a small test configuration may not need the guarantee, but the production values follow it. The runtime uses 8, 16 and 8 for 256 records. A data frame names the protocol that sends it (`enum NetFrameSender`, an argument of `NetBridgeTxBegin`). The bridge counts data frames per interface and sender, and keeps one place for each sender that has none there. One sender alone gets 6 of the 8. |
| Control reserve | A packet has a class: data or control (`NetPacketClass`). The context sets aside `ControlPackets` descriptors and `ControlBlocks[pool]` blocks per block pool for control packets (ARP, neighbor discovery, ACKs and similar replies). Data packets can only use the rest, so their limit is `MaxPackets - ControlPackets` descriptors and `BlockCount - ControlBlocks` blocks per block pool, and the reserve is free however much data is held. Control packets can use no more than the reserve, so control traffic is bounded too. A control builder is created with `NetPacketCreateWithClass`. Every block it takes, by append or prepend, is charged to the control reserve, and the charge ends when the block returns to its pool. Clones and copies keep the class of their source, and imported receive frames are data. A refusal is `OS_EBUSY` as for any exhausted pool, and a context without a reserve refuses control packets. The reserve must be smaller than every block pool, so data packets keep some. The runtime default is 64 descriptors and 64 and 16 blocks of the 256 byte and 2 KiB block pools. `NetBridgeTxBegin` reserves transmit records the same way, so a control frame is sent from its own records. The packet class reaches the transmit bridge. Every IP packet is a data frame, except one that waited for its neighbor: it leaves as a control frame, so the data under way does not hold it back. Data and control frames have separate record limits per interface, so either class makes progress. Per-flow scheduling remains a later concern. |
| Socket operations | Removed on 2026-12-23. Each Internet socket now has one request slot in its record, for a bind, connect or listen (see section 3 of [inet-sockets-design.md](inet-sockets-design.md)). The rest of this row records the engine as it was built. `operations/operation.[ch]`, `engine.c`, `endpoint.c` and `passes.c`. A worker command is reported when its function returns, which fits configuration but not a connect, send or receive that ends later. An operation record (`NetOpRequest_t`, typed as bind, connect, accept, send or receive) lives from `NetOpSubmit` until its completion is delivered. Its states are QUEUED (accepted), STARTING, PENDING (the Start handler returned `OS_EINPROGRESS`: dispatched, not ended) and DONE, so a dispatched operation is never mistaken for a completed one. A socket is an endpoint (`NetOpEndpointOpen`) with a client and an opaque key. The engine never reads the object behind the key. The caller keeps it alive until the `Released` hook runs, which is only after the endpoint is closed and each of its operations has ended and been delivered or dropped. This replaces holding the manager execution lock across a worker hand-off: validation of a handle does not keep the socket alive, but the endpoint does. The Start and Cancel handlers get the time of the work item that runs them. A request has an ID chosen by the client, which names it in a cancel. Send and receive are charged their length in bytes, and every request its descriptors, against limits for the whole engine, the client and the endpoint, checked at accept and given back when the operation ends. The record taken at accept is also the completion record, so ending an operation needs no new memory and cannot fail. A consumer that has no room (`Deliver` returns `OS_EBUSY`) holds back only its own endpoint, and the undelivered records still count against the operation limits. Cancel, close and client close need no queue space, since they only set flags and link records that exist into lists where each record occurs at most once. They work while every submission is refused. A queued operation ends at once with `OS_ECANCELLED`. A pending operation calls Cancel once. `OS_EOK` ends it immediately; `OS_EINPROGRESS` keeps its endpoint and charges until `NetOpComplete` confirms that access has stopped. Cancellation preserves the final transferred byte count. A delivery resume arriving during a blocked Deliver callback is latched for the next attempt. Shutdown also waits for producer wake callbacks to return. Closing an endpoint cancels all its operations and drops its completions, because nobody waits for them. All state is behind one mutex that is never held while a handler or hook runs. The engine is a protocol module that `NetOpAdd` adds to a stack. Its work runs in the module slot of the pass (`WORK_MODULE` in `stack/core/pass.c`), it takes part in the shutdown, and it wakes the worker through `WakeWorker` of the module services after other threads add work. The stack does not know it. `NetProtocolsAdd` adds it before the Internet socket layer (`stack/inet`, see [inet-sockets-design.md](inet-sockets-design.md)), which configures its hooks and handlers on the engine: each Internet socket is an endpoint, bind and connect are operations, and the Released hook is where a socket ends. The local socket domain still runs under the manager execution lock. |
| Command admission | `NetCoreSubmit` enters a gate (a counter and a closed bit in one atomic) before it publishes, and leaves it after. Shutdown and destroy close the gate and are idle only when no submitter is inside and the queue is empty, so a command that was accepted always runs and is reported, and none is accepted after idle. |
| Receive admission | Receive hooks enter a gate (a counter and a closed bit in one atomic), like command submission does. `NetBridgeStopAdmission` closes it, and the bridge is idle only when no hook is inside, so a hook that was between the admission check and taking a record is counted. Without it, shutdown could report idle, the worker could leave, and the hook could then queue a buffer that nobody drains. |
| Runtime shutdown | The worker never gives up. `NetworkRuntimeStop` waits for a bounded time and can be called again. Between calls the worker, hooks and records stay in place. |
| Path selection | `NetPathSelect` chooses among routes whose interface can carry frames now, and returns the MTU. `NetPathIsCurrent` compares the route and interface generations. `NetRouteTableLookup` stays the raw prefix lookup. |
| Protocol modules | `NetCoreAddModule` adds a module (`NetModule_t` in `stack/core/module.h`): the EtherTypes it receives, its timer and interface-event functions, and its part in the shutdown. A module is told once to quiesce, the stack is idle only when every module is, and the stack frees its modules when it is destroyed. See the [protocol module interface](protocol-module-design.md). |
| Frames in adapter slots | No frame waits in the bridge, and the egress queues of the text above are gone. A sender begins a frame (`NetBridgeTxBegin`), which takes a transmit record and an adapter slot, writes the frame into the slot through `NetFrame_t` and commits or aborts it within the same work item. Every refusal comes back at once: `OS_EBUSY` without a record or a free adapter slot, `OS_ENOENT` for a binding that is gone, `OS_ENOTCONNECTED` for an interface that cannot send. A failed commit is reported the same way, so the completion function only sees results of the adapter. The sender waits and tries again. An interface that cannot send still holds at most its share of records, and adapter slots belong to one adapter. See the [direct transmit build design](tx-direct-build-design.md). |
| Port entries | The bridge has one port entry per concurrent device and port. A release names the exact terminal revision processed by the worker. Reuse requires that revision to remain current, all received buffers to have returned and the logical interface to have been removed. The worker asks once, and the bridge keeps the request until these hold. A closed interface keeps its port entry so a later physical removal still reaches it. A buffer that cannot be returned keeps its port entry. |
| Late consumers | Installing the hooks replays the state of each running adapter and then its link, because the adapter reports a link only when it changes. |
| Packet metadata | Layer ranges and checksum results can only be set on a sealed packet, so they can never describe bytes that later change. The origin can be set at any time. |
| Destroy | `NetCoreDestroy` checks the bridge, the command queue and every count of the packet layer before it frees anything, so a refusal leaves the whole stack usable. |
| Admission | The worker accepts received frames for any interface with the instance attached. The administrative state only gates transmit. Protocol stages decide how an administratively down interface treats received traffic. |
| Logical interface and binding | A logical interface (`NetInterfaceRef_t`) is created the first time a device and port reports an MTU, and lives until an explicit command or physical device removal removes it. It holds the administrative state, the MTU and link address of the attached adapter, and is the interface that routes name. An adapter instance is attached to it as a binding with its own generation (`NetBindingRef_t`), and the generation changes on every attach and detach. A replaced or closed driver only detaches the binding: the administrative state and routes stay, the carrier goes down, and path selection treats the interface as unusable until the next driver is running. Everything that touches an adapter keeps a binding reference: `NetBridgeTxBegin` and `NetPath_t` take and carry one, a received packet records the binding it arrived on, and the begin of a frame compares the generation again, so a frame for an old binding is refused with `OS_ENOENT` and never reaches a later one. An interface with an attached adapter cannot be removed (`OS_EBUSY`). Loopback is `NET_INTERFACE_KIND_LOOPBACK`: it has no device, port, link address or binding, and is usable when administratively up. The table only supports it. Nothing creates it yet. The registry Removed hook removes the interface, its addresses and routes. Driver replacement preserves that configuration for ports the replacement still exposes. Ports omitted by its capability reply are removed. |
| Addresses and zones | `net/address.[ch]`. A logical interface holds addresses with a family, prefix length, state (tentative, preferred, deprecated, invalid) and lifetimes, kept in one bounded table. Lifetimes are absolute times, so an address turns deprecated and then invalid without anyone changing the table, and `NetAddressEntryGetNextChange` tells when. Every interface has a public zone ID that is nonzero, unique and never reused. IPv6 link-local unicast (`fe80::/10`) and scoped multicast (`ff01` interface-local and `ff02` link-local) addresses carry the zone of their interface, and the same link-local address on two interfaces is two entries. Source selection (`NetAddressTableSelectSource`) follows RFC 6724 section 5 in a reduced form over the addresses of one interface: same address as the destination, smallest scope that still reaches it, preferred over deprecated, longest common prefix, first added. A candidate must have at least the scope of the destination, and tentative and invalid addresses are never candidates. A bound source is the only candidate. Addresses change through `NET_COMMAND_ADDRESS_ADD` and `NET_COMMAND_ADDRESS_REMOVE`, and are dropped with their interface. |
| IP output | `output/output.[ch]`, `output-send.c` and `output-select.c`. A transport sends one packet with `NetOutputSend`: destination with zone, optional source and interface, protocol, IP attributes, a `WriteSegment` function with the length of its segment, the sender for the bridge and a completion. ICMP, UDP and TCP send this way. The call resolves the zone to an interface (RFC 4007 section 7), chooses, looks up the neighbor, writes the frame and commits it, and keeps nothing. `NetOutputSelectChoice`, which is internal to output (`output-private.h`), chooses the interface, next hop and source together (RFC 6724 section 4): routes are ranked as in `NetPathSelect`, and a route is only usable when its interface has a source for the destination, so a better route without an address never hides a worse route with one. The choice (`NetOutputChoice_t`) holds the path with its binding, the source and its lifetime change, the generations, the neighbor, the path MTU and the effective MTU. The neighbor cache, the path MTU function and the frame builder are set per address family (`NetOutputSetNeighbors`, `NetOutputSetPathMtu`, `NetOutputSetBuilder`), so ARP, neighbor discovery and the IP modules plug in without a change here. The call ends in one of four ways. The bridge has the frame (`OS_EOK`). The link address is being asked for (`OS_EINPROGRESS`): the finished frame waits in a packet block on the neighbor entry, at most 4 per entry, the oldest makes room for a fifth, and the frames leave in order when the answer arrives. There is no room (`OS_EBUSY`), and the sender tries again later. Or the packet cannot be sent, for example with `OS_ENOENT` or `OS_ENOTCONNECTED` when the binding is gone. The completion runs once in the first two cases, with the transmit result or the reason the frame was dropped, and never in the others. It must not send. A frame keeps the route and the header values it was built with, and a datagram is never sent twice. A datagram larger than the lower of the interface and path MTU fails with `OS_EMSGSIZE`, since fragmentation is not done here. An interface without an adapter (loopback) fails with `OS_ENOTSUPPORTED` until loopback delivery exists. Until 2026-12-23 output kept a request for every packet, with waits, a new choice after a change, limits per account and a work source of its own. A silent host could hold all of them. |
| Output finalization | `NetOutputQueryChoice` uses the same path, source and PMTU selection as a send. The PMTU function receives the selected path and source, so separate paths to one destination can keep separate limits. The IP attributes of a packet carry hop limit, traffic class, flow label and fragmentation policy. After selection, the builder of the address family appends the link and IP headers to the frame, and the `WriteSegment` function of the packet appends the transport header and the payload, with the chosen source in its pseudo-header checksum. The packet names the length of that segment (`SegmentLength`), so the IP header and the MTU check do not wait for it. Connected transports must bind a source explicitly. |
| Output cancellation | Removed on 2026-12-23. A packet that output took cannot be cancelled. Its completion runs when the frame has left or was dropped. The bridge still cancels a slot at the adapter, for a frame that is aborted or whose submit failed. |
| Wake-up | The adapter worker signals a latched event once per hook. The sleep protocol with conditional signal suppression is not used, so it needs no interleaving proof. |

### Packet API in use

The stack uses only part of the packet API today. The rest is there for the
transports that come next (UDP, TCP, ICMPv6). It is tested in `testing/net/`
but has no caller in netd yet.

| Area | Used by the stack today | Waits for a transport |
| --- | --- | --- |
| Building | `NetPacketCopyRange`, `NetPacketWrite`, `NetPacketSeal` (the ICMP echo reply). Frames are no longer built as packets. They are written into the adapter slot with `NetFrameAppend` and `NetFrameAppendPacket` (Ethernet, IPv4, ARP, the output engine) | `NetPacketCreateWithClass` and `NetPacketAppendCopy`, for a transport that keeps data to send, and `NetFrameSetChecksum`, for a transport header. Headroom above zero and `NetPacketPrependCopy` have no planned user, since headers go into the frame |
| Views and copies | `NetPacketImport` (bridge receive), `NetPacketCloneRange` (UDP receive), `NetPacketCheckCopy`, `NetPacketCopyTo`, `NetPacketRelease`, `NetPacketDiscard` | Nothing |
| Facts about a packet | `NetPacketIsSealed`, `NetPacketGetLength`, `NetPacketGetClass`, `NetPacketGetMetadata`, `NetPacketSetOrigin`, `NetPacketSetLayer` | Nothing |
| Checksum | `NetChecksumInit`, `NetChecksumAddBytes`, `NetChecksumAddPacket`, `NetChecksumFinish`, `NetChecksumIsValid` (IPv4, ICMP) | `NetChecksumAddPseudoIpv4`, `NetChecksumAddPseudoIpv6`, for UDP and TCP |
| Storage and context | `NetStorageNextReturn` and the other return functions (bridge receive), `NetPacketGetStats` | Nothing |

`NetPacketCreate` is the short form of `NetPacketCreateWithClass` for a data
packet, and only the tests call it. `NetPacketContextIsFaulted` is a diagnostic
accessor that the tests read. `NetPacketValidate` is internal to the packet
layer (`stack/packet/packet-private.h`). Sealing runs it.

### Contracts to settle before the protocol stages

The packet stage does not implement these. Each protocol stage depends on them, so
the rules are recorded here.

- **Socket operations and lifetime.** `OSHandleValidate` does not keep a service
  object alive. An operation that reaches the worker therefore holds a reference
  on its socket from the moment it is accepted until its terminal completion. The
  worker never reads a socket without such a reference. Cancel, close and client
  exit are ordered: cancel marks the operation and still delivers exactly one
  terminal completion; close cancels every operation of the socket and completes
  only after they have; a client that exits closes all of its sockets the same
  way. Descriptor and byte limits per client and per socket are checked when an
  operation is accepted, not when it runs. The operation engine implemented this
  until 2026-12-23. The Internet socket layer has a simpler form of it now. A
  socket has one request at a time, and its data goes through the pipes, so it
  needs no limits of this kind. The manager keeps a socket and its pipes until the
  `Released` hook has run for it. A close drops the result of the request, and the
  manager answers the client.
- **Shutdown participation.** Neighbor waits, reassembly queues, sockets and
  timers belong to a module that was added with `NetCoreAddModule`. Quiesce
  refuses new work, cancels waits and releases packets and timers. IsIdle
  reports that nothing is held. A module must not start a long-lived wait
  after Quiesce.
- **Path invalidation.** A change of a route, an address, an interface state or a
  neighbor entry changes a generation. Every packet chooses from the tables as
  they are when it is sent. A frame that waits for a link address is already
  built, so it keeps its route. It ends when its link or interface is lost. (Until
  2026-12-23 the wait was an output request, which chose again after a change.)

The adapter registry still serializes packet-path calls under one lock, so more
stack workers would not by themselves raise throughput. Multi-queue support and
cross-worker packet transfer should follow measured, working dual-stack behavior.

The time budget of a stack pass is checked between work items, so it does not
bound a wait inside one item. A backend call (transmit acquire, submit, cancel
and receive release) waits for the registry lock, which the registry worker holds
while it services a port. The worker now holds it for one port at a time and
hands it on in order, so the wait is bounded by one port's budgeted work, not by
a sweep of all ports. This only narrows the problem. Three measurements show how
much is left, and the runtime logs a warning (at most once per second) when one
gets worse than the pass budget:

- `NetworkAdapterRegistryLockStats_t` (from
  `NetworkAdapterRegistryGetLockStats`): the longest wait of a caller, how many
  waits there were, and the longest hold of the worker.
- `NetCoreStats_t.PassOverruns` and `PassMaxNanoseconds`: passes that ran over
  `MaxPassNanoseconds`, so one item was slow.
- `NetCoreStats_t.TimerLateMaxNanoseconds` and `TimerLateTotalNanoseconds`: how
  late timers ran.

Collect them in the in-guest integration runs with traffic on several ports and
a pending driver attach. If the waits stay above the pass budget, the next steps
are, in order: move driver attach out of the locked section, give each port its
own lock for polling and consumer hooks, and then replace the transmit and
receive-release calls with bounded hand-offs (a queue the adapter worker drains)
so that the stack worker never waits for the registry at all.

