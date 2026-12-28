# Recovery and lifecycle

[Documentation index](README.md)

## Creation

`VirtioNetDeviceCreate` works with the adapter lock held, in this order:

1. Set up the PCI transport with its DMA context.
2. Negotiate the features and read the MAC address.
3. Set up the interrupt and its event descriptor.
4. Publish the adapter with `EthernetRegister` and read the link.

The adapter comes last, once everything it can call is there. The log then has the line
`virtio-net ready device=`. When a step fails, `main.c` tears the device down at once.

## Queue states

| State | Meaning |
| --- | --- |
| `VIRTIO_NET_QUEUES_STOPPED` | No queue can be used. A failed prepare can leave a queue behind, which the next stop releases. |
| `VIRTIO_NET_QUEUES_PREPARED` | Both queues exist. Receive slots can be added. Nothing is sent, polled or notified. |
| `VIRTIO_NET_QUEUES_RUNNING` | `DRIVER_OK` is set, and frames move in both directions. |

## Stop

`VirtioNetQueuesStop` resets the device and waits until its status reads 0. From then on the
card reaches no memory. The driver takes every slot out of both queues and destroys them.
The common code then gives each open packet the result "cancelled".

The common code stops the card when a session closes, and after a prepare that failed.
Every prepare belongs to a new session.

When the reset fails, the queues and the state stay as they are, because the card may still
use the slots. The stop can be repeated. It does nothing before the transport is set up or while
that is being released.

## Failures

| Failure | What happens |
| --- | --- |
| Prepare fails | The `open` of netd is refused with the error. The common code stops the card and unmaps the pools first. If the card does not stop, the pools stay mapped, and the next `open` or the teardown tries again. |
| The queue is full | The packet is refused with `OS_EBUSY`. |
| The DMA transfer cannot begin | The packet is refused with the error. |
| The packet was not queued, and its DMA transfer cannot be ended | The packet stays accepted and the session faults. The stop cancels it. |
| A notification after a batch or a poll fails | The packets stay accepted, as the card may have seen them. The session faults, and the stop cancels them. The queue takes no new packet until then. |
| The notification of the start fails | `start` returns the error and the session faults. |
| The DMA transfer of a finished packet cannot be ended | The packet completes with the error and the session faults. The slot is used again only after the transfer has ended. |
| The card returns a wrong descriptor | The session faults. The queue is not read again. |
| The card needs a reset or has failed | The session faults. |

A fault is reported once per session. It doesn't stop the card. netd closes the session
then, and the close stops the queues. See
[Recovery in netd](../../../../services/netd/docs/recovery-and-lifecycle.md).

## Teardown

`VirtioNetDeviceDestroy` takes the adapter off the list of the common code first, so no
client finds it any more. Then it stops the device, releases the interrupt, the packet
pools and the PCI transport, in this order. The pools are mapped through the DMA context of
the transport, so they go before it.

A step that fails ends the attempt. The device stays on the list of `main.c`, and a second
registration of it is refused. The unload tries once more. If that fails as well, it turns the PCI
function off, so the card can't reach memory that the process gives back.

The driver doesn't let go of a single device while the system runs. `OnDeviceRemove`
answers `OS_ENOTSUPPORTED`.

## Tests

| Test | What it covers |
| --- | --- |
| [virtio_test.py](../../../../testing/netadapter/virtio_test.py) | The driver and the common code with models of DMA, the queues and the card, together with the session code of netd. Counts the notifications. `--sessions-only` leaves netd out, `--mutation-check` checks that faults are found. |
| [virtio_registry_test.sh](../../../../testing/netadapter/virtio_registry_test.sh) | `main.c` and `interrupt.c`: registration, events, failed setups and teardowns, unload. |
| [virtio_dma_test.py](../../../../testing/virtio_dma_test.py) | The split queue: publish, notify and submit, with the event index and failures. |
| [virtio_transport_test.py](../../../../testing/virtio_transport_test.py) | The PCI transport. |
| [virtio_ipc_test.c](../../../../testing/netadapter/virtio_ipc_test.c) | A boot test with the real driver and queues, started with [run_qemu.py](../../../../testing/netadapter/run_qemu.py) `--virtio`. |
| [ping_boot.py](../../../../testing/net/ping_boot.py) | A normal image on a virtual link. `--iommu intel` and `--iommu smmuv3` put the card behind an IOMMU. |

The boot test needs an image built with `VALI_VIRTIO_NET_TESTS=ON`. It passes with the line
`VIRTIO NET PASS all:` in the serial log.
