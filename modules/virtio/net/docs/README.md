# Virtio network driver

`virtio-net` drives modern Virtio network cards on PCI. Each card is one Ethernet
port for netd. This directory has only the part that knows the card: PCI setup, the
two packet queues, the Virtio header and the interrupt.

The common Ethernet code in [modules/eth/common](../../../eth/common) does the rest.
It has the `ctt_netadapter` protocol, the client session, the packet pools with
their DMA mappings, and the saved results. The e1000e, GENET, RP1 GEM and USB CDC
drivers use the same code. It calls this driver through the callbacks of
`struct EthernetOperations`, with the adapter lock held.

| Document | Contents |
| --- | --- |
| [Architecture](architecture.md) | Files, callbacks, features, interrupt, the layout of a slot, queues and limits. |
| [Flows](flows.md) | Start of a session, sending, receiving, notifications and link changes. |
| [Recovery and lifecycle](recovery-and-lifecycle.md) | Creation, queue states, stop, failures, teardown and tests. |

What both sides of the protocol have to do is described in these places:

- [netadapter.gr](../../../../protocols/contracts/netadapter.gr): the messages, and the
  rules for retries.
- [netadapter-private.h](../../../eth/common/netadapter-private.h): sessions, pool
  checks, batch replay, admission and acknowledgements in the common code.
- [Adapters in netd](../../../../services/netd/docs/adapters.md): the client side.
