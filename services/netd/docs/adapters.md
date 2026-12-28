# Adapter infrastructure

[Documentation index](README.md)

## Layers and state

The registry identifies a port by `(device UUID, port number)`. Its `AdapterEntry`
contains the state of the entry (`enum AdapterEntryState`, see
[Registry entry states](recovery-and-lifecycle.md#registry-entry-states)), the
current driver, dedicated Gracht client, pending replacement driver and
transport reply state. A `NetAdapterSession_t` contains one port's protocol
session and packet state.

| Layer | Main state | Responsibility |
| --- | --- | --- |
| Registry and transport | `AdapterEntry` | Discovery, serialization, client endpoint, attachment and removal. |
| Session core | `NetAdapterSession_t`, `AdapterIntent`, `AdapterControl` | Lifecycle, caller requests and one outstanding control operation. |
| Batch/recovery scheduler | `AdapterWindow`, `AdapterAck`, `AdapterDrain` | Batches awaiting retirement, ACK deadlines and missing completions. |
| Packet queues | `AdapterLease`, `AdapterTx`, `AdapterRx` | Caller tokens, queued TX, RX delivery and fixed copy storage. |
| Buffer manager | `NetBufferManager_t` | SHM regions, slot state, lease sequences and completion capacity. |

The registry entry is in [registry-private.h](../adapters/registry/registry-private.h).
The session structures are in
[session-private.h](../adapters/session/session-private.h),
[lease.h](../adapters/session/lease.h) and [buffers.c](../adapters/session/buffers.c).

## Identities

Several counters solve different problems. They must not be substituted for one
another. All of them except the serials and message IDs start again with a new session.

| Identity | Meaning |
| --- | --- |
| Session `(id, generation)` | Selects the exact driver session. Both values must be nonzero. |
| Batch ID | Orders TX and RX publications together for the whole session. |
| Packet ID | Queue, slot and submission sequence identify one use of a slot in the pool of its direction. The first packets of both directions have the same ID, so the direction is always compared too. |
| Local lease sequence | Rejects stale or repeated local release/submit operations after slot reuse. |
| Completion sequence | Orders final packet results across TX and RX for the whole session. |
| Control serial | Matches a core reply to the currently pending logical request. |
| Gracht message ID | Routes a transport reply; each resend gets a new transport message. |
| Drain request ID | Identifies one recovery enumeration attempt; each retry uses a new ID. |

Batch replay keeps the same session, direction, batch ID and descriptor
array. Piggybacked ACK cursors may advance. A repeated `open` names the same two
pools and the same values. Counters do not wrap; exhaustion must
fail or close safely instead of making an old message appear current.

## Session startup

```mermaid
stateDiagram-v2
    [*] --> INFO
    INFO --> OPEN: capabilities accepted
    OPEN --> PRIME: session open, driver has both pools
    PRIME --> START: RX batches resolved and minimum RX posted
    START --> RUNNING: start reply
    RUNNING --> CLOSING: close requested
    CLOSING --> CLOSED: close reply
```

This diagram shows the normal path. Close and error paths are described in
[Recovery and lifecycle](recovery-and-lifecycle.md).

`get_info` must report usable limits. Automatic MTU selection starts
with `min(current_mtu, 1500)`, raises it to the driver minimum if needed, then
validates the result. An explicit configured MTU is validated without silently
changing it. netd creates both pools when it has accepted the limits.

One `open` sets up everything: it carries both pools, the MTU, the receive filter
and the checksum offloads. netd asks for the offloads that both the driver offers
(`supported_features`) and the configuration allows (`NetAdapterConfig_t.Features`,
both by default). The driver maps the pools and prepares its queues before it answers.
The reply must enable exactly those features, and returns the session and the initial
link. A refused `open` leaves nothing behind at the driver, so netd frees the pools.

netd then posts RX batches before `start`. All of them must have known admission
results, and at least `min_rx_slots` must be outstanding. Administrative `RUNNING` and
physical link `UP` are separate. TX requires both.

A session is started once and ends with its close. Nothing stops a session and starts
it again. A port that must start over gets a new session.

## Shared pools and slot layout

Each port allocates one TX pool and one RX pool. A pool is a shared region split
into fixed-size slots. Each slot reserves aligned frame space plus the driver's
required headroom and tailroom. Page-rounded SHM, buffer-manager records, lease
tables, session state, completion tracking and RX copy storage are checked against
the configured memory budget. Allocator/kernel bookkeeping is outside that budget.

The driver receives SHM handles and offsets. It prepares mappings or bounce
buffers; a CPU pointer returned to the consumer is not a DMA address. Adjacent
slots in the region need not be physically adjacent, so netd keeps every slot
within one page: the slot size is rounded up to the cache line and then to a
power of two, 2048 bytes for a 1500-byte MTU. A driver can then give each slot to
its device as one range. Both pools are granted read
and write access, because a driver may write its own header into the headroom
of a TX slot, padding after a short frame, or a checksum the frame asked for.

The pools count as offered **before** `open` is sent. From that point, even a
missing reply can mean the driver is using them (`enum __ManagerState` in
[buffers.c](../adapters/session/buffers.c)):

| State of the pools | What ends the use by the driver |
| --- | --- |
| Not offered yet | Nothing to end. |
| Offered, `open` was refused | The refusal. The driver has kept nothing. |
| Offered, no answer to `open` | Only the proof that the DMA of the device has ended. |
| Session open | The reply to `close`, or the same proof. |

After that the memory is freed as soon as all local packet tokens are released.

## Two levels of packet state

The buffer manager tracks whether CPU or driver access is permitted:

| Buffer state | Meaning |
| --- | --- |
| `SLOT_FREE` | Available from the free list. |
| `SLOT_HELD` | Reserved locally; CPU access is permitted. |
| `SLOT_PENDING` | Descriptor prepared; admission is not yet known. |
| `SLOT_DRIVER` | Driver accepted the descriptor and has not completed it. |
| `SLOT_READY` | Final result recorded; CPU access/release also requires resolved admission. |

The usual path is `FREE -> HELD -> PENDING -> DRIVER -> READY -> FREE`.
Rejection changes `PENDING` back to `HELD`. A completion may arrive before its
admission and produce `READY` with admission still unresolved. That slot cannot
be delivered or released yet. A rejected descriptor needs a fresh lease and
submission sequence before a new submission.

The adapter queue separately tracks local responsibility:

| Queue state | Meaning |
| --- | --- |
| `ADAPTER_LEASE_TX_BUILDING` | Caller is writing a direct TX packet. |
| `ADAPTER_LEASE_QUEUED` | TX awaits batching, or RX is being added to a batch. |
| `ADAPTER_LEASE_PREPARED` | Descriptor belongs to a batch that may have reached the driver. |
| `ADAPTER_LEASE_RX_RETAINED` | Consumer accepted an RX pool packet and must release it later. |
| `ADAPTER_LEASE_FREE` | No active local packet for this slot. |

A `PREPARED` queue entry is not proof of driver admission. Buffer state, admission
and completion checks still decide whether it can be reused.

A pool is zero when it is created. After that netd never clears a slot, so a
slot taken for a new lease still holds the bytes of its last use. A pool
belongs to one session, which means those bytes are frames the same driver
was handed or wrote itself. Three rules keep them from going anywhere else:

- A TX caller writes every byte of the length it submits.
- The driver writes its own header in the headroom and the padding of a
  short frame before the device reads them.
- An RX consumer reads only the length the driver reported.

## Batches, completion records and available capacity

Batch submission is one-way. A successful transport send only publishes the
request. `batch_admitted` provides one ordered result per descriptor. A consumed
batch can contain accepted and rejected descriptors; a successful batch status
alone does not mean all packets were accepted.

Accepted descriptors each produce one logical final completion. Delivery may
repeat or arrive out of order. netd validates event contents before applying
them, checks packet identities, and deduplicates completion sequences. TX success
means the device finished reading the frame, not that a remote peer received it.

Two cumulative ACK cursors advance only across a contiguous processed prefix:

- Batch ACKs allow the driver to discard saved admission results.
- Completion ACKs allow it to discard saved final results.

Neither ACK substitutes for packet completion or resolves an unknown admission.
Sending an ACK does not restore capacity locally: validated driver progress must
confirm retirement. netd keeps batch descriptors/results until that confirmation.
Admission replay storage can be retired while packets from that batch are still
with the driver.

New work is limited by free pool slots, per-direction outstanding limits,
completion-record capacity and the unretired batch window. RX posting reserves
at least one completion position for TX. The scheduler alternates RX and TX when
both can publish, and handles ACK/drain work even while a control query is
pending. See [request-scheduler.c](../adapters/session/request-scheduler.c) and
[events.c](../adapters/session/events.c).

## Defaults and bounds

| Setting | Current default or bound |
| --- | --- |
| Registry entries | 16 total port entries across devices. |
| Requested TX / RX slots | 32 / 128, capped by driver limits. |
| Memory budget | 1 MiB per session for packet resources and associated core bookkeeping. |
| Batch window | 4 requested; hard core maximum 8; also capped by driver. |
| Records per batch | At most 39; also capped by driver. |
| Gracht frame size | At most 2048 bytes, including its 11-byte header. |
| Retry interval / send limit | 1000 ms / 3 sends including the initial attempt. |
| Poll interval | 100 ms while the driver holds TX packets, 2000 ms otherwise. The first poll follows the reply to `open`. |
| Longest sleep of the stack worker | 100 ms. The worker wakes earlier for a driver message, a wake-up, or the next deadline of a port or of the stack. |
| RX pool packets held by consumers | Up to 96 requested, reduced so that a quarter of the RX slots, and at least the driver minimum and one slot, stays with the driver. |
| RX copy slots | Up to 16 requested, capped by RX slot count; allocated at setup. |
| Failed local attachment retry | At most once per second. |
| Reattach after a failed session | After 1 second, then twice as long for each further failure, at most 30 seconds. Starts again after 60 seconds in `RUNNING`. |

Defaults are defined in [session.h](../adapters/session/session.h),
[session-private.h](../adapters/session/session-private.h) and
[registry-private.h](../adapters/registry/registry-private.h); negotiated sizing is in
[session.c](../adapters/session/session.c). The adapter pool and queue path preallocates packet
storage. This does not imply that Gracht, the driver, consumer code or local socket
transfers perform no allocations.
