/**
 * Copyright, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 * 
 * Virtio network driver: the PCI device, its two packet queues and its
 * interrupt. The common Ethernet code (modules/eth/common) has the netadapter
 * protocol, the client session and the packet pools. It calls this driver
 * through the callbacks in struct EthernetOperations.
 *
 * Hold the adapter lock (EthernetLock) when calling these functions, except
 * from the fast interrupt handler. Device and packet slot pointers must not be
 * used after the lock is released.
 *
 * The lock serializes protocol requests and deferred interrupt work. The fast
 * handler acknowledges the interrupt and wakes the executor, which processes
 * packets. Reset must succeed before shared packet memory can be detached,
 * because the hardware may still be using it.
 */

#ifndef __VIRTIO_NET_H__
#define __VIRTIO_NET_H__

#include <ddk/interrupts/interrupt.h>
#include <ds/list.h>
#include <stdatomic.h>
#include <virtio/virtio.h>

#include "../../eth/common/netadapter.h"

// Device feature bit: the device fills a checksum the driver asks for in a
// transmit header (VIRTIO_NET_HDR_F_NEEDS_CSUM).
#define VIRTIO_NET_F_CSUM (1ULL << 0)
// Device feature bit: the device may mark received frames as checked
// (VIRTIO_NET_HDR_F_DATA_VALID), or hand over frames whose checksum still
// has to be filled (VIRTIO_NET_HDR_F_NEEDS_CSUM).
#define VIRTIO_NET_F_GUEST_CSUM (1ULL << 1)
// Device feature bit for reporting its hardware address (MAC address).
#define VIRTIO_NET_F_MAC (1ULL << 5)
// Device feature bit for reporting link state.
#define VIRTIO_NET_F_STATUS (1ULL << 16)
// Features the driver asks for, and the ones it cannot run without.
#define VIRTIO_NET_FEATURES_WANTED \
    (VIRTIO_NET_F_MAC | VIRTIO_NET_F_STATUS | VIRTIO_NET_F_CSUM | VIRTIO_NET_F_GUEST_CSUM)
#define VIRTIO_NET_FEATURES_REQUIRED VIRTIO_NET_F_MAC
// Header flags. NEEDS_CSUM: the checksum at ChecksumStart + ChecksumOffset
// holds only the pseudo-header sum and must be filled. DATA_VALID: the device
// checked the checksum of a received frame.
#define VIRTIO_NET_HDR_F_NEEDS_CSUM 1U
#define VIRTIO_NET_HDR_F_DATA_VALID 2U
// Receive slots that the client must post before it can start the port.
#define VIRTIO_NET_MIN_RX_SLOTS 4
// Number of entries requested for each device packet queue. This is the most
// that the common library allows with 4 KiB pages. A device can offer less.
// Each packet takes one entry.
#define VIRTIO_NET_QUEUE_SIZE 256
// Most results that one pass takes from a queue, so other work can run between
// the passes.
#define VIRTIO_NET_POLL_BUDGET 64

/** 
 * @brief Header placed before each frame in device-visible packet memory.
 *
 * The header lies in the headroom of the client's packet slot, directly in
 * front of the frame. The client can change that memory at any time, so copy a
 * received header once and use only the copy.
 *
 * Modern Virtio always includes NumBuffers. For legacy Virtio, that field
 * requires VIRTIO_NET_F_MRG_RXBUF. This driver uses the modern header and
 * negotiates MAC/STATUS, and the checksum features when the device offers
 * them. It uses no merged receive frames and no segmentation offload. Each
 * received frame uses one buffer. The 16-bit fields are little endian, the
 * byte order of every CPU this driver runs on, so they are used as they are.
 */
PACKED_TYPESTRUCT(VirtioNetHeader, {
    // Checksum/offload flags. Zero for transmit.
    uint8_t  Flags;
    // Segmentation type. Zero when offload is unused.
    uint8_t  GsoType;
    // Header length used by segmentation offload.
    uint16_t HeaderLength;
    // Segment size used by segmentation offload.
    uint16_t GsoSize;
    // Byte offset where checksum calculation begins.
    uint16_t ChecksumStart;
    // Byte offset of the checksum field.
    uint16_t ChecksumOffset;
    // Number of buffers in this frame. One for normal RX, zero for TX.
    uint16_t NumBuffers;
});

_Static_assert(sizeof(VirtioNetHeader_t) == 12, "modern Virtio network header");

/**
 * @brief What the packet queues can take. Changed only by the callbacks that
 * prepare, start and stop the queues.
 */
enum VirtioNetQueueState {
    // There is no queue that can be used. A prepare that failed can leave a
    // queue behind in this state. The next stop releases it.
    VIRTIO_NET_QUEUES_STOPPED,
    // Both queues exist. Receive slots can be queued, but no frame can be sent.
    VIRTIO_NET_QUEUES_PREPARED,
    // The device moves frames in both directions.
    VIRTIO_NET_QUEUES_RUNNING
};

// Interrupt data shared between the fast handler and the executor.
typedef struct VirtioNetInterruptResource {
    // Register offset used to acknowledge the device interrupt.
    uint32_t            IsrOffset;
    // MSI-X shares vector zero between queues and configuration changes.
    int                 MsixEnabled;
    // Interrupt bits saved for the executor to process.
    atomic_uint_fast8_t PendingStatus;
} VirtioNetInterruptResource_t;

/**
 * @brief State of one device. The adapter lock serializes access.
 */
typedef struct VirtioNetDevice {
    // Entry in the device list of main.c. The key is the device ID.
    element_t                    Header;
    // Handle of the common Ethernet code. Its Controller field points back at
    // this structure.
    EthernetDevice_t             Adapter;
    // Discovered bus descriptor. main.c frees it together with the device.
    BusDevice_t*                 BusDevice;
    // PCI access and device-reset state.
    VirtioPciTransport_t         Transport;
    // Queue where writable receive buffers are submitted.
    VirtioSplitQueue_t*          ReceiveQueue;
    // Queue where frames to send are submitted.
    VirtioSplitQueue_t*          TransmitQueue;
    // What the two queues can take.
    enum VirtioNetQueueState     QueueState;
    // Features successfully negotiated with the device.
    uint64_t                     Features;
    // MAC address, read once when the device is created.
    uint8_t                      Mac[6];
    // State passed between interrupt handling stages.
    VirtioNetInterruptResource_t InterruptResource;
    // Registered interrupt identifier, when present.
    DeviceInterrupt_t            Interrupt;
    // Executor event used to process deferred interrupts, or -1.
    int                          EventDescriptor;
} VirtioNetDevice_t;

/**
 * @brief Set up a discovered device and publish its network adapter.
 *
 * On failure the partial state is kept, and VirtioNetDeviceDestroy must be
 * called to release it.
 *
 * @param device Zeroed storage for the device.
 * @param busDevice Discovered bus descriptor. It must stay valid until the
 *                  device is destroyed.
 * @return OS_EOK, or the error of the step that failed.
 */
__EXTERN oserr_t
VirtioNetDeviceCreate(
    _InOut_ VirtioNetDevice_t* device,
    _In_    BusDevice_t*       busDevice);

/**
 * @brief Unpublish and stop a device, and release its resources.
 *
 * Also releases a device whose creation failed at any step. The caller frees
 * the structure and the bus descriptor afterwards.
 *
 * If reset fails, the device may still use its queues or shared memory. Clients
 * can no longer find it then, but its resources stay allocated.
 *
 * @param device Device to destroy.
 * @return OS_EOK if released, otherwise a reset or cleanup error. On error, the
 *         caller must keep the device for another cleanup attempt.
 */
__EXTERN oserr_t
VirtioNetDeviceDestroy(
    _InOut_ VirtioNetDevice_t* device);

/**
 * @brief ReadLink callback: read the link state of the device.
 *
 * The device does not tell its speed or duplex. The speed is reported as zero,
 * which means unknown, and the duplex as full.
 *
 * @param adapter Adapter of the device to read.
 * @param link Receives the link.
 * @return OS_EOK on success, or the error that prevented the read.
 */
__EXTERN oserr_t
VirtioNetReadLink(
    _In_  EthernetDevice_t* adapter,
    _Out_ struct PhyLink*   link);

/**
 * @brief Translate negotiated Virtio features into the contract's checksum
 * features. VIRTIO_NET_F_CSUM gives TX_CHECKSUM, and VIRTIO_NET_F_GUEST_CSUM
 * gives RX_CHECKSUM.
 * @param features Features the device and driver agreed on.
 * @return CTT_NETADAPTER_FEATURE bits the driver can offer.
 */
__EXTERN uint64_t
VirtioNetChecksumFeatures(
    _In_ uint64_t features);

/**
 * @brief Register the device interrupt and the executor event used to process it.
 *
 * The fast interrupt handler only acknowledges the interrupt and signals the
 * executor. The executor later handles packet completions and protocol work
 * while holding the adapter lock.
 * 
 * @param device Device whose interrupt is being registered.
 * @return OS_EOK on success, or an error if registration fails.
 */
__EXTERN oserr_t
VirtioNetRegisterInterrupt(
    _In_ VirtioNetDevice_t* device);

/**
 * @brief Disable and release the device interrupt and its executor event.
 */
__EXTERN oserr_t
VirtioNetUnregisterInterrupt(
    _In_ VirtioNetDevice_t* device);

/**
 * @brief Acknowledge the interrupt and wake the executor from the fast handler.
 * 
 * @param functionTable Interrupt function table provided by the kernel.
 * @param resourceTable Interrupt resource table provided by the kernel.
 * @return Interrupt handling result required by the kernel.
 */
__EXTERN irqstatus_t
OnFastInterrupt(
    _In_ InterruptFunctionTable_t*,
    _In_ InterruptResourceTable_t*);

/**
 * @brief Prepare callback: create the packet queues for a new session.
 *
 * Resets the device and negotiates the features again. The device stays stopped
 * until VirtioNetQueuesStart. Each receive slot of the client needs an entry in
 * the receive queue, so a device that offers a smaller queue is refused.
 *
 * @param adapter Adapter of the device. Its session has a receive pool.
 * @return OS_EOK on success, or the first error that prevents setup. After an
 *         error VirtioNetQueuesStop must release what was created.
 */
__EXTERN oserr_t
VirtioNetQueuesPrepare(
    _In_ EthernetDevice_t* adapter);

/**
 * @brief Start callback: let the device use the prepared queues.
 *
 * Sets DRIVER_OK, and then notifies the device once about the receive slots that
 * were posted before. The Virtio specification allows no notification earlier.
 *
 * @param adapter Adapter whose queues are prepared.
 * @return OS_EOK on success, or the error of the device or the notification.
 */
__EXTERN oserr_t
VirtioNetQueuesStart(
    _In_ EthernetDevice_t* adapter);

/**
 * @brief Stop callback: reset the device and destroy both packet queues.
 *
 * Queue memory is only released after reset succeeds. The queues then hold no
 * packet slot any more, and the common code cancels the slots. Can be called at
 * any time, also before the device was set up.
 *
 * @param adapter Adapter of the device being stopped.
 * @return OS_EOK when the device can no longer reach any memory. Otherwise the
 *         error, and the call can be repeated.
 */
__EXTERN oserr_t
VirtioNetQueuesStop(
    _In_ EthernetDevice_t* adapter);

/**
 * @brief Submit callback: queue one accepted packet slot.
 *
 * The Virtio header and the frame are given to the device as one range. For a
 * frame to send, this writes the header into the headroom of the slot, and
 * zeros behind a frame that is too short. Admission has checked that the slot
 * has room for both. The completion of a short frame reports its own length.
 *
 * The device is not notified here. VirtioNetBatchEnd, VirtioNetPoll and
 * VirtioNetQueuesStart do that, once for all packets that were queued.
 *
 * On OS_EINPROGRESS the packet stays accepted, because the DMA cleanup failed.
 * The common code then faults the session, and a stop finishes the cleanup.
 *
 * @param adapter Adapter of the device that will process the packet.
 * @param slot Accepted packet slot.
 * @return OS_EOK if queued, OS_EBUSY if the queue is full or not ready for this
 *         direction, OS_EINPROGRESS if recovery is needed, otherwise the error
 *         that kept the packet out of the queue.
 */
__EXTERN oserr_t
VirtioNetQueuePacket(
    _In_ EthernetDevice_t* adapter,
    _In_ EthernetSlot_t*   slot);

/**
 * @brief BatchEnd callback: notify the device once about the packets of a batch.
 *
 * Does nothing before the start. When a notification fails, the packets stay
 * accepted and the session faults. The stop then cancels them.
 *
 * @param adapter Adapter whose batch was queued.
 */
__EXTERN void
VirtioNetBatchEnd(
    _In_ EthernetDevice_t* adapter);

/**
 * @brief Poll callback: complete the packets that the device has finished.
 *
 * Takes at most VIRTIO_NET_POLL_BUDGET results from each queue. Signals the
 * interrupt event again when there can be more. The receive slots of dropped
 * frames go back into the queue, and the device is notified once about them.
 *
 * @param adapter Adapter of the device whose queues are checked.
 */
__EXTERN void
VirtioNetPoll(
    _In_ EthernetDevice_t* adapter);

#endif
