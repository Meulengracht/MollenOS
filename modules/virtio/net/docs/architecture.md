# Driver architecture

[Documentation index](README.md)

## Files

| Source | Responsibility |
| --- | --- |
| [main.c](../main.c) | Module entry points, the list of devices, the fast interrupt handler and the events it signals. |
| [device.c](../device.c) | Creation and teardown of a device, the MAC address and the link. |
| [interrupt.c](../interrupt.c) | Setup and release of the interrupt and its event descriptor. |
| [queue.c](../queue.c) | The packet queues: prepare, start, stop, submit, notify and poll. |
| [virtio-net.h](../virtio-net.h) | Structures, limits and declarations. |
| [PCI transport](../../common/pci.c) | Shared with virtio-blk: capabilities, DMA context, feature negotiation, device status. |
| [Split queue](../../common/queue.c) | Shared with virtio-blk: descriptors, the available and used ring, notifications. |

## Callbacks

| Callback | Function | Work |
| --- | --- | --- |
| `Prepare` | `VirtioNetQueuesPrepare` | Reset the device, negotiate the features, read the link, create both queues. |
| `Start` | `VirtioNetQueuesStart` | Set `DRIVER_OK`, then notify the receive queue. |
| `Stop` | `VirtioNetQueuesStop` | Reset the device, empty and destroy both queues. |
| `Submit` | `VirtioNetQueuePacket` | Put one packet slot into its queue. |
| `BatchEnd` | `VirtioNetBatchEnd` | Notify the device once about the batch. |
| `Poll` | `VirtioNetPoll` | Take the finished packets out of both queues. |
| `ReadLink` | `VirtioNetReadLink` | Read the link state. |

## Features

[virtio-net.yaml](../virtio-net.yaml) matches vendor `0x1af4` with the device IDs
`0x1000` and `0x1041`. A card must offer the modern interface (`VIRTIO_F_VERSION_1`)
and a MAC address (`VIRTIO_NET_F_MAC`). The driver also uses these when they are offered:

- `VIRTIO_NET_F_STATUS`, the link state. Without it the link counts as up.
- `VIRTIO_NET_F_CSUM`: the card fills the checksum of a frame to send. netd sees this
  as `TX_CHECKSUM`.
- `VIRTIO_NET_F_GUEST_CSUM`: the card may hand over received frames whose checksum it
  has checked, or whose checksum is still missing. netd sees this as `RX_CHECKSUM`.
- `VIRTIO_F_ACCESS_PLATFORM`, handled by the PCI transport. Behind an IOMMU that
  translates, a card must offer it.

QEMU offers the checksum features only with a backend that carries the Virtio header,
such as a tap device. Its user and socket backends don't, so netd fills those checksums
itself. The driver uses no segmentation offload, no merged receive buffers, no more than
one pair of queues and no event index.

The features are negotiated again for every session. A card that no longer offers a
checksum the session uses is refused at prepare with `OS_ENOTSUPPORTED`.

The MAC address is read once, when the device is created. netd reads it once per
session, so a later change in the card must not reach the receive filter. The link is
one 16-bit field. It is read at creation, at every prepare, when netd asks for it, and
after a configuration interrupt. The card tells neither its speed nor its duplex. The
speed is reported as 0, which means unknown, and the duplex as full while the link is up.

## Interrupt and lock

A device has one interrupt, by MSI-X or a shared line. The fast handler saves why the
interrupt came and signals an event descriptor. With MSI-X the queues and the
configuration share one vector, so both causes are saved. With a line, the handler
reads the ISR register and leaves an interrupt alone that is not from this card.

`OnEvent` handles the event later, with the adapter lock held. It polls the queues, or
checks the device status and reads the link. The event names its descriptor and never
the device, because the device can be gone by then.

One lock covers all adapters of the module (`EthernetLock`). The driver has no job and no
timer of its own. After a lost interrupt the drain request of netd finds the packets, as it
polls the queues too.

## Layout of a slot

netd allocates the packet pools. The common code maps each slot for the card when the
session is opened, and each slot is one range of device addresses. Every frame has a
Virtio header of 12 bytes directly in front of it, in the same slot. GET_INFO asks for
12 bytes of headroom, and admission refuses a packet with less.

```mermaid
flowchart LR
    TXH[12-byte Virtio header] --- TXF[Frame to send] --- TXP[Zeros up to 60 frame bytes]
    RXH[12-byte Virtio header] --- RXF[Received frame, up to 1514 bytes]
```

Header, frame and padding are one range, so a packet takes one descriptor. For a frame
to send, the driver writes the whole header, and zeros behind a frame below 60 bytes. A
slot can hold bytes of an earlier packet in both places. For a received frame the card writes
the header. The DMA transfer starts at the header, and its length counts the 12 bytes.

netd can write to a slot at any time. A changed header can ask the card for an offload
that was not negotiated, but it can't reach other memory, as address and length are in
the descriptor. The driver copies a received header once, and checks and uses only the copy.

## Queues and limits

Queue 0 receives and queue 1 sends. Both are created at prepare and destroyed at the stop.

| Property | Value |
| --- | --- |
| Entries per queue | 256 requested. The card can offer less. |
| Slots per pool | 128, from the common code. |
| Receive slots before the start | At least 4. |
| Results per poll | 64 from each queue. Then the driver signals its own event for another pass. |
| Largest frame | 1514 bytes, with an MTU of 1500. |

A receive queue with fewer entries than the receive pool has slots is refused at prepare,
with one error line and `OS_ENOTSUPPORTED`. netd posts all of its slots, and gives a
session up when the driver keeps refusing them. A small transmit queue is allowed. A
frame that finds it full gets `OS_EBUSY`.
