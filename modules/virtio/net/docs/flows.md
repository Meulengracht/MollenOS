# Flows

[Documentation index](README.md) · [Flows in netd](../../../../services/netd/docs/flows.md)

## Start of a session

```mermaid
sequenceDiagram
    participant N as netd
    participant E as Common Ethernet code
    participant D as virtio-net
    participant V as Virtio card
    N->>E: open with both pools
    Note over E: Maps every slot of both pools
    E->>D: Prepare
    D->>V: Reset, negotiate features, create both queues
    E-->>N: session, features and link
    N->>E: post_rx_batch (several)
    E->>D: Submit for each slot, BatchEnd
    Note over D: The slots are in the queue. The card is not notified.
    N->>E: start
    E->>D: Start
    D->>V: Bus mastering on, DRIVER_OK
    D->>V: One notification for the receive queue
```

The receive slots are posted before the card runs. The Virtio specification allows a
driver to fill its queues before `DRIVER_OK`, but not to notify the card. The notification
after `DRIVER_OK` tells the card about all of these slots at once.

## Notifications

Putting a packet into a queue and notifying the card are two steps:

- `VirtioSplitQueuePublish` adds the packet to the available ring.
- `VirtioSplitQueueNotify` tells the card once about everything that was added since the
  last notification. It writes nothing when nothing was added. It also writes nothing when the
  card has asked for no notifications, which a card does while it works through the ring.

The second call has a full memory barrier before it reads what the card asks for. Without
the barrier the driver could see an old "no notification" flag of a card that has just stopped
looking at the ring. The packet would then wait for the next one.

The driver notifies the card at three places:

| Place | Queue |
| --- | --- |
| `VirtioNetQueuesStart`, after `DRIVER_OK` | Receive, for the slots posted before the start. |
| `VirtioNetBatchEnd` | The queue that got the packets of the batch. |
| `VirtioNetPoll`, after the receive queue was read | Receive, for the slots of dropped frames that went back. |

virtio-blk uses `VirtioSplitQueueSubmit`, which does both steps for each request.

## Send a frame

1. Admission in the common code checks the packet and reserves its result.
2. `VirtioNetQueuePacket` writes the header and the padding. A packet that asks for a
   checksum gets `VIRTIO_NET_HDR_F_NEEDS_CSUM` with the start and the offset of the checksum.
3. It begins the DMA transfer of the slot and adds the slot to the transmit queue.
4. `VirtioNetBatchEnd` notifies the card after the last packet of the batch.
5. The card reads the frame and returns the descriptor with an interrupt. The poll ends the
   DMA transfer and completes the slot with the length that netd gave, without the padding.
   A card that reports written bytes for a sent frame has made an error (`OS_EPROTOCOL`).

## Receive a frame

1. The card writes its header and the frame into a slot, and returns the descriptor.
2. The poll ends the DMA transfer with the length from the card. Only then may the driver
   read the slot.
3. It copies the header and checks it. The frame must have 14 to 1514 bytes and lie in one
   buffer. No segmentation may be used. Checksum flags are only valid when the feature was
   negotiated, and a checksum to fill must lie in the frame. A frame that breaks one of these
   rules completes with `OS_EPROTOCOL` and no bytes.
4. A frame for the MAC address of the card or for everyone is completed. If its checksum is
   missing, the driver fills it first. A frame with a checksum flag is reported as verified.
5. A frame for another address is counted as dropped, and its slot goes back into the
   queue. netd gets no result for it.

At the end of the poll the card is notified once about all slots that went back.

## Link changes

A configuration interrupt makes `OnEvent` read the device status. A card that needs a reset
or has failed faults the session. Otherwise the driver reads the link again, and the common code
sends `link_changed` when it differs. A stopped card reports no change, so prepare reads
the link too. netd gets that link with the reply to `open`.
