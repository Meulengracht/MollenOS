# Naming

[Documentation index](README.md)

This page records the words the netd code uses, so new code picks the same
ones. It describes the code as it is. One exception to the rules is left: the
older socket code, listed under "Small rules". The general rules of the project
are in [GUIDELINES.md](../../../GUIDELINES.md), and the words that names must
avoid are listed under "Documentation rules" in [AGENTS.md](../../../AGENTS.md).

## Prefixes

| Prefix | Used for | Examples |
| --- | --- | --- |
| `Network*` | A part that exists once per process and keeps global state | `NetworkAdapterRegistry*` (the adapter registry), `NetworkManager*` (the socket manager), `NetworkRuntime*` (the runtime) |
| `Net*` | An object, of which there can be several | `NetCore*`, `NetBridge*`, `NetPacket*`, `NetInet*` |

`NetAdapter*` is the session core of one adapter port. There is one session
for each port, and its object is `NetAdapterSession_t`.
`NetworkAdapterRegistry*` is the registry in front of the sessions. It exists
once, and it holds the sessions and the lock. A registry function whose name
ends in `Locked` must be called with the registry lock already held.

## Making and ending things

| Pair | Meaning | Examples |
| --- | --- | --- |
| `Create` / `Destroy` | Allocate an object, hand out a pointer to it, and free it again | `NetCoreCreate`, `NetBridgeCreate`, `NetOutputCreate`, `NetAdapterCreate` |
| `Create` / `Release` | Make an object that can have several references. `Create` hands out the first reference, and `Release` gives one reference back. | `NetPacketCreate`, `NetPacketRelease` |
| `Init` / `Destroy` | Set up a structure the caller already has. `Init` may allocate inside it, and `Destroy` frees that again. Where nothing is allocated there is no `Destroy`. | `NetRingInit`, `NetCommandQueueInit`, `NetStorageInit`, `NetBridgeRxInit`, `NetGateInit` |
| `Initialize` | Start a part that exists once per process and is never stopped | `NetworkAdapterRegistryInitialize`, `NetworkManagerInitialize` |
| `Add` / `Remove` | Put something into a table or into the stack, and take it out | `NetInterfaceTableAdd`, `NetRouteTableAdd`, `NetCoreAddModule` |
| `Start` / `Stop` | The runtime and its worker, and the traffic of one adapter session | `NetworkRuntimeStart`, `NetworkRuntimeStop`, `NetAdapterStart`, `NetAdapterStop` |
| `Open` / `Close` | A session with a driver, or a socket | `NetAdapterClose`, `NetInetSocketOpen`, `NetInetSocketClose` |

A protocol module is added with `Add`, which creates it and adds it to the
stack in one call: `NetArpAdd`, `NetIpv4Add`, `NetInetAdd`. The stack frees its
modules when it is destroyed, so they have no `Remove`.

## Stopping work

| Word | Meaning |
| --- | --- |
| `Stop` | The runtime stops: `NetworkRuntimeStop`. |
| `Shutdown` | The stack drains: `NetCoreShutdown`. It is called again until nothing is left. |
| `Quiesce` | A module or engine refuses new work and lets go of what it holds: `NetOutputQuiesce`, `NetModule_t.Quiesce`. |
| `StopAdmission` | The bridge refuses new frames and received buffers: `NetBridgeStopAdmission`. |

They nest. `NetworkRuntimeStop` makes the worker call `NetCoreShutdown`, and
that calls `NetBridgeStopAdmission`, `NetOutputQuiesce` and the `Quiesce` of
every module.
`NetworkManagerSocketShutdown` is the shutdown of one socket and belongs to the
socket API.

## Callback tables

| Word | What it is | Examples |
| --- | --- | --- |
| `Hooks` | What the adapter registry, the control module or the Internet socket layer calls on its consumer | `NetworkAdapterRegistryHooks_t`, `NetControlHooks_t`, `NetInetHooks_t` |
| `Callbacks` | What a core calls on its connecting layer | `NetAdapterCallbacks_t`, `NetDhcpClientCallbacks_t` |
| `Backend` | The registry as the bridge sees it | `NetBridgeBackend_t` |
| `Services` | What the stack offers a module | `NetModuleServices_t` |
| `Handlers` | What a socket gives UDP or TCP, and the function for one EtherType or IP protocol | `NetUdpHandlers_t`, `NetTcpHandlers_t`, `NetEthernetHandler_t`, `NetEthernetHandlerEntry_t`, `NetIpv4Handler_t` |
| `Source` | One kind of work of a worker | `NetSchedulerSource_t`, `NetBridgeGetTxResultSource` |

The output engine also takes a neighbor cache and a `Builder` from the modules
that set them (`NetOutputSetNeighbors`, `NetOutputSetBuilder`).

## The inbound path

| Word | Meaning |
| --- | --- |
| `Rx` | The received buffers that the bridge holds, and their records: `NetBridgeRxInit`, `NetBridgeRxHasWork` ([rx.c](../stack/wire/bridge/rx.c)). |
| `Ingress` | The work source of the stack that turns received buffers into packets: `NetCoreGetIngressSource`, `WORK_INGRESS` ([ingress.c](../stack/core/ingress.c)). |

## The outbound path

| Word | Meaning |
| --- | --- |
| `Output` | Sending IP packets: the engine `NetOutput_t`, one packet `NetOutputPacket_t` and the call `NetOutputSend` ([output.h](../stack/routing/output/output.h)). |
| `Waiting` | A finished frame that waits on a neighbor entry for its link address: `NetOutputWaitingFrame_t`, `NetOutputSendWaiting` ([neighbor.h](../stack/routing/output/neighbor.h)). |
| `Frame` | One frame while it is written into an adapter slot: `NetFrame_t` ([frame.h](../stack/base/packet/frame.h)). It is open from `NetBridgeTxBegin` until `NetBridgeTxCommit` or `NetBridgeTxAbort`. |
| `Tx` | In the bridge, a transmit from `NetBridgeTxBegin` until its result is delivered, and its record. In `adapters/`, an adapter slot that a frame is written into (`NetAdapterTxPacket_t`). |

## Words with more than one use

- Resolve. `NetPacketResolve` and `NetInetResolveRecord` turn a
  reference into its record and check the generation. `NetNeighborCacheResolve`
  finds the hardware address of a next hop.
  `NetOutputResolveTarget` fills in the zones of scoped addresses.
- Port entry and binding. A port entry is what the bridge keeps for one device
  and port of the registry. A binding (`NetBindingRef_t`) is one attachment of
  an adapter instance to a logical interface.
- Port table. In the bridge it is the list of adapter ports
  ([ports.c](../stack/wire/bridge/ports.c)). A transport port table
  (`NetPortTable_t`, [ports.h](../stack/protocols/transport/ports.h)) holds the UDP or
  TCP ports of the sockets, and its records are called entries.
- Slot and generation. A slot is the index of a record in a fixed table. The
  generation changes every time the slot gets a new record, so an old
  reference stops matching ([slot.h](../stack/base/util/slot.h)). A pool slot in
  `adapters/` is a buffer in shared memory, and the module slot of a pass is a
  place in the order of the work sources. The bridge uses one word for each
  kind: an interface slot is the slot of a `NetInterfaceRef_t`
  (`interfaceSlot`), a port entry has a port index (`portIndex`,
  `NetBridgeLifecycleEvent_t.PortIndex`), a receive or transmit record has a record
  index (`recordIndex`), and an adapter slot is the transmit buffer that
  `NetworkAdapterRegistryTxAcquire` hands out. The request slot of an Internet
  socket (`NetInetRequest_t`) is the place in its record for one bind, connect or
  listen.
- Source. A work source, a source address (`NetAddressTableSelectSource`) or
  the packet that a copy reads from (`sourceRef`).
- Retired and released. A retired record is never used again, because its
  generation is used up (`NET_SLOT_STATE_RETIRED`).
  A released port entry or packet reference is given back and can be used
  again (`NetBridgeReleasePort`, `NetPacketRelease`).
- Dropped and refused. A received frame that a protocol gives up is dropped,
  and the drop is counted by its reason (`NetEthernetDrop`, `NetIpv4Drop`, the
  `Dropped` counters). Work that is not let in is refused: the output engine
  refuses a packet, the neighbor cache a neighbor and the bridge a received
  buffer (the `Refused` counters). A frame that output already took and that
  finds no place later is dropped, and its completion says so.
- Request and record. A request is what a caller asks for, such as the bind,
  connect or listen of a socket (`NetInetRequest_t`). A record is the entry that
  a part keeps in one of its tables. A variable that holds a record is named
  `record`, and the array of records is `Records`. Output keeps neither.

## Small rules

- A function that reads a value uses `Get`: `NetPacketGetLength`,
  `NetCoreGetStats`. A function that takes the next item out of a queue uses
  `Next` without `Get`: `NetBridgeRxNext`, `NetStorageNextReturn`. A function
  that only reads the next deadline uses `GetNextDeadline`:
  `NetTimerGetNextDeadline`.
- A function that answers yes or no uses `Is` or `Has`, or a verb in the third
  person that reads as a question: `NetBridgeIsIdle`, `NetBridgeRxHasWork`,
  `NetCommandQueueHasPending`, `NetAddressEquals`, `NetAdapterMatchesSession`,
  `NetAddressNeedsZone`, `NetRangeFits`.
- An out parameter ends in `Out`: `packetOut`, `statsOut`. The structure that
  an `Init` function fills and a destination buffer keep their own names.
- A file-local function or structure starts with `__`. The only exception is
  the older socket code in `sockets/manager.c` and `sockets/domains/local.c`,
  such as `SocketMonitor`.
