# Direct transmit build design

[Documentation index](README.md)

Status: implemented. Slots are no longer cleared, the frame object exists
([frame.h](../stack/base/packet/frame.h)), the bridge has begin, commit and abort
([tx.c](../stack/wire/bridge/tx.c)) and no egress lists, and the output engine,
IPv4 and ARP write their frames straight into the adapter slot.
`NetBridgeTxEnqueue` and `NetEthernetBuildFrame` are removed. The text below
is the design as it was written before the work, with the points where the
code went another way corrected. "Today" in it means the code before this
change, and that code is gone.

2026-12-23: two things changed since. `NetBridgeTxBegin` takes the protocol that
sends, and the bridge keeps its data places per protocol. The requests of the
output engine are gone. `NetOutputSend` writes one frame and keeps nothing, and a
frame waits only for a link address, on the neighbor entry
([output.h](../stack/routing/output/output.h)). The parts about the bridge below
describe the code as it is. "The output engine" and what the text says about
requests describe the code of this change.

This document covers two changes to the transmit path of netd:

1. A frame is written straight into its adapter slot by the layers that know
   its bytes. The sealed frame packet that is built first and copied later
   goes away.
2. `NetBuffersAcquire` stops clearing the slot it hands out.

Both must be in the tree before UDP and TCP are written. Each transport
plugs into the output engine through the `Finalize` and `Build` functions, and
those two functions are what this design changes. A transport written against
today's contract would have to be written a second time.

## What one frame cost before the change

The path of one IPv4 datagram, as the code ran it before this change. Nothing in
this table exists any more except `NetBuffersAcquire`, which no longer clears:

| Step | Where | Work |
| --- | --- | --- |
| Segment | `Finalize` of the request | A new packet descriptor and a header block for the transport header. ICMP had no `Finalize`. |
| Frame | `NetEthernetBuildFrame` in `ethernet.c` | A second descriptor and a 256 byte block. 34 header bytes were copied into it, the payload was added as slice references, padding was copied for a short frame, and the packet was sealed. |
| Admission | `NetBridgeTxEnqueue` in `tx.c` of the bridge | A transmit record. The frame waited in the egress list of its interface. |
| Slot | `NetBuffersAcquire` ([buffers.c](../adapters/session/buffers.c)) | The whole slot was cleared under the registry lock. |
| Copy | `__EgressSubmit` in `egress.c` of the bridge, a deleted file | `NetPacketCopyTo` walked the slices and copied the frame into the slot. The frame packet was released. |

The slot size is the headroom, the frame capacity and the tailroom, rounded up
to a cache line and then to a power of two. With an MTU of 1500 that is 2048
bytes for GENET, the RP1 GEM and virtio-net. A TCP ACK of 54 bytes therefore
cleared 2048 bytes to send 54. A full frame cleared 2048 bytes and copied 1514.

The receive side paid the same price. Every slot that is posted to the driver
goes through `NetBuffersAcquire` ([batches.c](../adapters/session/batches.c)),
so each received frame also cost 2048 cleared bytes.

## Part 1: stop clearing slots

### What the clearing protects, and what already covers it

| Concern | Why the clearing is not needed |
| --- | --- |
| Old bytes become readable by the driver | A pool is created for one session (`NetBuffersCreate`) and is zero when it is created. A slot only ever holds frames of that session: transmit frames the driver was handed, and receive frames the driver wrote itself. The clearing hides nothing from it. |
| Old bytes go out as padding of a short frame | The adapter contract already says that drivers initialize the padding ([netadapter.gr](../../../protocols/contracts/netadapter.gr)). GENET, the RP1 GEM and virtio-net clear it inside the slot (`GenetTransferSubmit`, `Rp1GemTransferSubmit`, `__PrepareTransmit` in [queue.c](../../../modules/virtio/net/queue.c)). |
| Old bytes in the headroom reach the device | GENET clears its 64 byte status block for every frame (`__WriteTransmitStatus`). virtio-net writes all 12 bytes of its header into the headroom for every frame (`__PrepareTransmit`). The RP1 GEM hands the device the frame alone on transmit. |
| Old bytes inside the frame are sent | Today `NetPacketCopyTo` writes every byte up to the submitted length. Part 2 keeps that true with a rule of the frame object: the length is the count of bytes the stack wrote. |
| Old bytes of a received frame reach the stack | The stack only reads the length the driver reported, and that length is checked against the posted capacity (`__ValidateCompletionResult` in `buffers.c`). |

One case changes. A driver that reports more received bytes than it wrote hands
the stack bytes of an earlier frame of the same adapter, where it used to hand
it zeros. Both are wrong data from a faulty driver, and the driver already
sees all traffic of its adapter. The change is accepted for that reason.

### The change

- `NetBuffersAcquire` keeps resetting its private slot record and no longer
  writes to the slot memory.
- The comments on `NetBuffersAcquire` in `buffers.h` and `buffers.c` and the
  sentence "Pool slots are zeroed when taken for a new lease" in
  [adapters.md](adapters.md) are replaced by the new rule.
- The pool comment in `netadapter.gr` gains one sentence: netd does not clear
  a slot between uses, and a driver must write every byte it lets the device
  send besides the frame itself. This is a comment only. The wire format and
  the ABI version stay as they are.

This part touches only `adapters/session`. It does not depend on part 2 and
lands first.

## Part 2: build the frame in the slot

### The frame object

A new pair of files, `stack/packet/frame.h` and `frame.c`, describes one frame
that is being written into an adapter slot. It sits in `packet`, so every
layer above may use it. It holds a plain pointer and names nothing from
`adapters/`, which keeps the include rules of the [README](README.md).

```c
typedef struct NetFrameChecksum {
    uint16_t Start;     // Frame offset of the first summed byte. Zero asks for nothing.
    uint16_t Offset;    // Offset of the checksum field from Start.
    bool     Udp;       // A computed zero is sent as 0xFFFF.
} NetFrameChecksum_t;

typedef struct NetFrame {
    uint8_t*           Data;      // First byte of the link header in the adapter slot.
    uint32_t           Limit;     // Most bytes the frame may hold.
    uint32_t           Length;    // Bytes written so far.
    NetFrameChecksum_t Checksum;  // Checksum the adapter fills in when the frame is sent.
    uint64_t           Record;    // Names the transmit record. Only the bridge reads it.
} NetFrame_t;
```

| Function | Contract |
| --- | --- |
| `NetFrameInit(frame, data, limit, record)` | Starts an empty frame in a buffer. The bridge calls it with the adapter slot. A frame whose `Data` is `NULL` is closed, and every function refuses it (`NetFrameIsOpen`). |
| `NetFrameAppend(frame, bytes, length)` | Copies `length` initialized bytes to the end of the frame. Returns `OS_EBUFFER` and writes nothing if they do not fit `Limit`. The bytes may not come from the buffer of the frame. |
| `NetFrameAppendPacket(packets, frame, packet, offset, length)` | Copies a checked range of a sealed packet to the end of the frame. Same refusal rule. The packet is only read. |
| `NetFrameSetChecksum(frame, start, offset, udp)` | Records the one checksum request of a frame. The checksum field holds the pseudo-header sum, so it must already be written, which is checked here with `OS_EBUFFER`. A second request gets `OS_EEXISTS`. |
| `NetFrameGetLength(frame)`, `NetFrameGetRemaining(frame)` | Bytes written so far, and bytes that still fit. A transport reads the length before writing its header to learn its own offset in the frame. |
| `NetFrameGetChecksum(frame)` | The checksum request, for the bridge. |

Three rules make the frame safe without a cleared slot:

- No function returns a pointer into the slot. Headers are prepared in a small
  local buffer and appended, the way `__WriteHeader` in
  [ipv4.c](../stack/protocols/ipv4/ipv4.c) already prepares its 20 bytes.
- `Length` only grows by bytes that were appended. The bridge submits
  `Length` and nothing else, so every byte the adapter is told to send was
  written during this build.
- A refused append leaves the frame as it was.

The packet core design left a direct-write API open and asked for "an explicit
commit contract and checks against stale views". These rules are that
contract. There are no views to go stale, because the slot is never readable
through the frame.

### The bridge

`NetBridgeTxEnqueue` is replaced by three functions. All of them run on the
stack worker.

| Function | What it does |
| --- | --- |
| `NetBridgeTxBegin(bridge, binding, packetClass, sender, frameOut)` | Checks admission, checks the binding, takes a transmit record and asks the adapter for a slot. On success `frameOut` describes an empty frame in that slot. `sender` is ICMP, UDP or TCP for a data frame (`enum NetFrameSender`), and is not looked at for a control frame. |
| `NetBridgeTxCommit(bridge, frame, completion)` | Submits `frame->Length` bytes with the checksum request of the frame. On success the frame is cleared and the completion is called exactly once later, with the result of the adapter. |
| `NetBridgeTxAbort(bridge, frame)` | Gives the slot back to the adapter and frees the record. Nothing is reported later. |

`NetBridgeTxBegin` returns:

| Status | Meaning |
| --- | --- |
| `OS_EOK` | The frame is open. |
| `OS_EBUSY` | No transmit record is free for this class, interface and sender, or the adapter has no free slot. The sender tries again later. |
| `OS_ENOENT` | The interface is gone or the binding was detached or replaced. |
| `OS_ENOTCONNECTED` | The bridge is not admitting, or the interface cannot send now. |
| `OS_EINVALPARAMS` | A bad class or interface slot, or a data frame without a sender. |

`Limit` is the lower of the slot capacity and the interface MTU plus the link
header. A frame that is too large for the interface therefore fails at the
append that crosses the limit, with `OS_EBUFFER`.

`NetBridgeTxCommit` refuses a frame shorter than the Ethernet header with
`OS_EINVALPARAMS`. When the commit fails for any reason, the bridge aborts the
frame itself and returns the error. The caller then holds nothing and gets no
result later. This replaces the local result that a failed egress step
delivered. With it the queue of local results and the `NET_BRIDGE_TX_DONE`
state are gone, and a completion function only ever sees a result of the
adapter.

A transmit record has these states. `NET_BRIDGE_TX_QUEUED` and
`NET_BRIDGE_TX_DONE` are removed and `NET_BRIDGE_TX_BUILDING` is new.
`NET_BRIDGE_TX_RESULT_READY` came on 2026-12-28 with stage 7 of
[one-worker-design.md](one-worker-design.md).

```mermaid
stateDiagram-v2
    FREE --> BUILDING: NetBridgeTxBegin
    BUILDING --> SUBMITTED: NetBridgeTxCommit
    BUILDING --> FREE: abort, or a failed commit
    BUILDING --> CANCEL_PENDING: the adapter refused the cancel
    CANCEL_PENDING --> FREE: a later cancel worked
    SUBMITTED --> RESULT_READY: the Transmitted hook
    RESULT_READY --> FREE: result of the adapter delivered
```

`CANCEL_PENDING` keeps the record and its adapter slot reserved and retries the
cancel, as before. The difference is that the sender is already done. The
record has no completion to call, so it goes straight to `FREE`. Begin, commit
and abort take no time value. A cancel that fails there is tried again on the
next run of the result work source, which then sets the usual retry time.

The adapter is asked for its slot before the record leaves the free list. A
busy adapter therefore costs neither a record nor one of its generations,
however often a sender tries.

#### One open frame at a time

A frame is open only inside one work item. The function that begins it commits
or aborts it before it returns to the scheduler. Nothing waits with a slot in
hand, so a slow neighbor or a full adapter can never keep slots from other
senders.

The bridge enforces this. It remembers the record of the open frame. A second
`NetBridgeTxBegin` while a frame is open is a bug of the caller: the bridge
aborts the open frame, logs it with `ERROR`, counts it in `TxBuildLeaks` and
then serves the new call. `TxAborted` counts every frame that was begun and
given up, by an abort or by a commit that failed.

#### What went away

- `egress.c` of the bridge: the egress lists, the egress work
  source, `EgressBusyUntil`, `NetBridgeEgressSlotFreed` and
  `NetBridgeCancelQueued`. No frame waits in the bridge any more.
- The frame reference in the transmit record, `__CheckSealedFrame` and
  `__ReleaseFrame`.
- The second binding check at egress time. The check now runs in
  `NetBridgeTxBegin`, and no time passes between it and the submit.

The packet core design states that work which waits on a path is an output
request and "never a built frame". Today a built frame still waits in the
egress list and needs the second check for that reason. After this change the
rule holds without an exception.

#### Fairness without the egress lists

The egress lists gave two guarantees. This is how each one is kept:

- An interface that cannot send must not hold back the others. Adapter slots
  belong to one adapter, and `TxPerInterface` still limits the records that
  the data frames of one interface can hold. Neither changes.
- One protocol must not keep the others from an interface (since 2026-12-23).
  Of the `TxPerInterface` places, the bridge keeps one for each protocol that has
  no data frame there. With 8 places and three protocols, one that sends alone
  gets 6. A protocol that finds no place therefore has a frame of its own under
  way, unless a failed cancel holds its place, and the end of that frame is its
  signal to try again.
- Control frames must not wait behind data. `TxControlReserve` still keeps
  records that data frames never take. An admitted frame also finds a slot,
  because one interface can hold at most `TxPerInterface + TxControlReserve`
  records (8 + 8 = 16 in the runtime) and an adapter has 32 slots. A driver
  can limit an adapter to fewer slots than that sum. The adapter reports its
  slot count in `NetAdapterStatus_t.TxSlots`, and the stack worker logs a
  warning and counts `BindingsShortOfTxSlots` each time such an adapter
  starts running (`__CheckTransmitSlots` in
  [lifecycle.c](../stack/core/lifecycle.c)). The adapter keeps working.

Waiting moves to the senders, where it already exists. (Since 2026-12-23 the
transports wait themselves, and the next two paragraphs are history.) An output
request
parks in `NET_OUTPUT_RECORD_WAIT_CAPACITY` and is woken by a transmit result
or its retry time. ARP sends again from its timer.

The order in which waiting requests try again is decided by the work source
of the engine (`__FindNextReady`).
Within a packet class the oldest request goes first. When requests of both
classes are ready, control and data take turns, starting with control. That
is the rule the egress lists had, so an ACK gets ahead of waiting data, and a
flood of control requests cannot hold the data back.

### The output engine

This section describes the engine with requests, which was removed on 2026-12-23.
`NetOutputSend` ([output-send.c](../stack/routing/output/output-send.c)) kept the
order of the steps and the checks of the lengths. It has no parking and no second
attempt: a refusal goes back to the sender.

An attempt keeps its order, with the frame opened before anything is built:

1. Choose the path and the source, and apply the path MTU.
2. Resolve the link address of the next hop. A pending neighbor parks the
   request. No slot is held while it waits.
3. Begin the frame. `OS_EBUSY` parks the request for capacity.
4. The builder of the address family appends the link header and the IP
   header.
5. The segment is appended: by `WriteSegment` of the request if it has one,
   otherwise the engine appends the payload packet itself.
6. The engine checks the frame and commits it.

Any failure after step 3 aborts the frame before the attempt returns, and is
counted in `FramesAborted`. A commit that fails ends the frame itself. If its
status says the frame never left, the request chooses again. Any other status
ends the request.

```mermaid
sequenceDiagram
    participant E as Output engine
    participant B as Bridge
    participant F as IPv4 builder
    participant T as Transport
    participant A as Adapter session
    E->>B: NetBridgeTxBegin
    B->>A: TxAcquire
    A-->>B: slot
    B-->>E: empty frame
    E->>F: Build
    Note over F: Append Ethernet and IPv4 header
    E->>T: WriteSegment
    Note over T: Append header, append payload range, set checksum
    E->>B: NetBridgeTxCommit
    B->>A: TxSubmit(Length)
    A-->>B: queued
    B-->>E: OS_EOK, request is COMMITTED
```

The interface changes in [output.h](../stack/routing/output/output.h):

| Today | After |
| --- | --- |
| `NetOutputConfig_t.Transmit` takes a sealed frame. | Three functions with one context: `BeginFrame`, `CommitFrame`, `AbortFrame` and `FrameContext`. The core points them at the bridge. |
| `NetOutputBuild_t` returns a new sealed frame packet and the link header size. | It appends the link header and the IP header to a `NetFrame_t` and reports the link header size. It is told the segment length (`NetOutputFrameInput_t.SegmentLength`), which the IP header needs for its length field. It no longer gets the packet context, since it makes no packet. |
| `NetOutputRequest_t.Finalize` returns a new sealed segment packet. | `WriteSegment` appends the transport header and the payload to the frame. It may set the checksum request. |
| The segment length is the length of the packet that `Finalize` made. | `NetOutputRequest_t.SegmentLength` states it at submit. Without `WriteSegment` it is the payload length. |

Because the lengths are known before any payload byte is copied, the engine
checks the MTU early. After step 4 it compares the IP header size plus
`SegmentLength` against `EffectiveMtu` and ends the request with `OS_EMSGSIZE`
if it does not fit. After step 5 it checks that the frame grew by exactly
`SegmentLength`. A transport that wrote another count than it declared is a
bug, so the frame is aborted and the request ends with `OS_EINVALPARAMS`.

The payload of the request is still only read, and the segment is written
again on every attempt. A request that chooses another interface or source
writes a new frame. `__CheckReturnedPacket`, `__ReleaseRefused` and the
checks for a builder that returns its own input go away with the packets they
guarded.

Errors that say the frame never left now come back from the call itself.
`OS_ENOENT` or `OS_ENOTCONNECTED` from `BeginFrame` or `CommitFrame` lets the
request choose again, counted against `MaxReselections` like the same
statuses in a transmit result. A result that arrives after a successful
commit is handled as before. This part is already in the engine, because the
`Transmit` function returns those statuses since step 3
(`NetOutputChooseAgainAfterRefusal`, counted in `FramesRefused`).

### The link layer and the protocols

- **Ethernet.** `NetEthernetBuildFrame` and `NetEthernetFrameInput_t` are
  replaced by `NetEthernetAppendHeader(frame, destination, source,
  etherType)`. The stack no longer pads a short frame. The driver does, as
  the adapter contract requires and as all three drivers already do.
  `g_padding` and `NET_ETHERNET_MAX_PROTOCOL_HEADER_SIZE` go away.
- **IPv4.** `__Build` appends the Ethernet header and its 20 byte header. It
  no longer creates a packet.
- **ARP.** `NetModuleServices_t.SendLinkFrame` takes the binding, the class
  and a `NetEthernetMessage_t`, which names the two link addresses, the
  EtherType and the message bytes. The core begins a frame, appends the
  header and the message (`NetEthernetAppendMessage`), and commits. A module
  never holds an open frame, so it cannot leak one.
- **ICMP.** The echo reply stays a private packet, because it may wait for a
  neighbor and must not keep a receive slot of the adapter. It has no
  `WriteSegment`, and the engine appends it.
- **UDP.** `WriteSegment` appends the 8 byte header with the folded
  pseudo-header sum in the checksum field, sets the checksum request and
  appends the payload packet.
- **TCP.** The payload of a request is a clone of a range of the
  retransmission storage. `WriteSegment` appends the header with its options,
  sets the checksum request and appends the range. Sent bytes go from the
  retransmission storage into the slot with one copy.

### Checksums

`NetBridgeTxCommit` copies `NetFrame_t.Checksum` into
`NetAdapterTxPacket_t.Checksum`. From there the existing code takes over: the
driver fills the checksum when the session has the offload, and
`NetAdapterTxSubmit` fills it in software otherwise
([tx.c](../adapters/session/tx.c)). The bridge never sets this field today, so
this is also the step that connects the offload to the stack.

### Failure and shutdown

- Abort and a failed commit both end in `TxCancel`. A cancel that fails keeps
  the record in `CANCEL_PENDING`, which already blocks reuse of the record.
- A submit can still be refused after the begin worked. `TxSubmit` then fails with
  `OS_ENOTCONNECTED` or `OS_ENOENT`, and the commit returns that status. When this
  was written the adapter could stop between the two, because the registry ran on
  another thread. Since 2026-12-26 both run in one work item of the stack worker, and
  nothing can come between them.
- `NetBridgeStopAdmission` makes `NetBridgeTxBegin` return
  `OS_ENOTCONNECTED`. There are no queued frames left to cancel. The bridge is
  idle when no transmit record is in use.
- A result that does not match its record, or whose frame is not with the adapter, is
  counted and ignored ([tx-results.c](../stack/wire/bridge/tx-results.c)).

### Threads and locks

Nothing changes in who runs what. Begin, the appends and commit run on the
stack worker. Results still arrive through the `Transmitted` hook. A frame takes no
lock. Until 2026-12-27 it took the registry lock twice, once in `TxAcquire` and once in
`TxSubmit`, and this change made the first hold shorter, because the 2048 byte clear
ran inside it.

## Cost after the change

One IPv4 datagram with a transport header of H bytes and a payload of P bytes:

| | Today | After |
| --- | --- | --- |
| Packet descriptors made per attempt | 2 (segment and frame) | 0 |
| Blocks taken per attempt | 2 | 0 |
| Bytes copied | H + 34, then 34 + H + P into the slot | 34 + H + P |
| Bytes cleared | 2048 | 0 |

The "today" column counts a transport with a `Finalize` function, which is how
UDP and TCP would be written against the current contract. ICMP has none and
makes one descriptor and one block per attempt.

## Steps

Each step builds, passes its tests and can be committed alone.

1. **Stop clearing slots.** Part 1 as described. Only `adapters/session`, the
   contract comment and `adapters.md` change.
2. **Add the frame object.** `frame.h`, `frame.c` and their host test. No
   caller yet.
3. **Change the bridge.** Add begin, commit and abort, and the `BUILDING`
   state. `NetBridgeTxEnqueue` stays for this step as a short wrapper: begin,
   `NetFrameAppendPacket` of the whole sealed frame, commit. The egress lists
   are removed here.
4. **Move the senders.** The output engine, the IPv4 builder, the Ethernet
   header function, `SendLinkFrame` and ARP change together, since they share
   the builder contract.
5. **Remove what is left.** `NetBridgeTxEnqueue`, `NetEthernetBuildFrame`, the
   order of waiting requests in the engine and the warning for an adapter
   with too few transmit slots. The tests that send a sealed packet do it
   with a helper of their own (`NetTestSendPacket` in
   `testing/net/core_access.h`), which begins a frame, copies the packet and
   commits. Update
   [packet-core-design.md](packet-core-design.md), [flows.md](flows.md),
   [threading.md](threading.md), [naming.md](naming.md) (the word `Egress`
   has no user left) and the file table in the [README](README.md).

## Tests

Host tests, all under `testing/`:

| Test | Change |
| --- | --- |
| `net_buffers_test.c`, `net_adapter_test.c` | The shared memory mock (`net_shm_mock.c`) fills a new pool with `0xA5` after creation in these tests, and a slot is used several times. A test fails if a frame handed to the fake driver holds a pattern byte inside its length. |
| `net/frame_test.c` (new, in place) | Every test starts with a buffer full of a pattern byte. Append up to and across the limit, a refused call leaves the frame and the buffer unchanged, a source inside the buffer is refused, a packet range arrives in order for every slice cut, and a checksum request whose field is not written yet is refused. |
| `net/bridge_test.c`, `net/bridge_thread_test.c` (deleted on 2026-12-28) | The egress order tests are replaced by admission tests for begin. New cases: abort frees the record and the slot, a failed commit reports once and never calls the completion, a failed cancel reaches `CANCEL_PENDING` and recovers, a second begin aborts the open frame and counts it, begin after `NetBridgeStopAdmission`. |
| `net/ethernet_test.c` | The builder tests become header tests. The padding cases are removed. |
| `net/ipv4_test.c`, `net/output_test.c`, `net/operation_output_test.c` (removed on 2026-12-23) | Frames have their real length (an ARP frame is 42 bytes, where the test expects 60 today). New cases: a `WriteSegment` that writes another count than `SegmentLength`, a datagram over the MTU is refused before any payload byte is copied, `OS_ENOENT` from begin makes the request choose again. |
| `net/stack_adapter_test.c`, `net/stack_lifecycle_test.c`, `net/stack_shutdown_test.c` | Follow the new bridge functions. Shutdown with a full adapter no longer has queued frames to cancel. |

`python3 testing/net/core_test.py` runs the host tests. The thread tests also
run under the thread sanitizer (`testing/net/tsan`).

The change affects every frame the system sends, so each of steps 1, 4 and 5
needs the three QEMU boots: AMD64, generic AArch64 and RPi4b. The first two
also run the ping test (`testing/net/ping_boot.py`), which uses virtio-net.
Its capture keeps seeing 60 byte frames for ARP and short echo replies,
because the driver adds the padding. That run is the check that virtio-net
clears the padding before it sends it.

No QEMU test sends frames through GENET or the RP1 GEM today. Their padding
code is covered by review of `GenetTransferSubmit` and `Rp1GemTransferSubmit`
for this design, and needs a ping on hardware (RPi4b and CM5) before step 4
is called done.

## Decisions to confirm

- **Receive slots.** This design stops clearing them together with the
  transmit slots, for the reasons in part 1. Keeping the clear for receive
  only would leave half of the cost in place.
- **Padding.** The stack stops padding and relies on the contract. The other
  choice is to append the zeros in `NetEthernetAppendHeader`'s caller, which
  costs up to 46 bytes per short frame and hides a driver that does not pad.
- **`SendLinkFrame` from bytes.** Modules do not get begin and commit. If a
  later module needs a link frame larger than a small buffer, that choice is
  looked at again.

## Not part of this design

- A UDP send that copies from the buffer of the client into the slot while
  the path is already resolved. `WriteSegment` can append from any memory, so
  the frame object allows it. It needs its own rules for the fallback when
  the request has to wait.
- Summing the payload while it is copied, for adapters without the offload.
  It saves the second pass in `__FillChecksum` and should follow a
  measurement.
- Scatter/gather and segmentation offload. Both need the adapter contract
  extension that the [stack design](ip-stack.md) describes.
