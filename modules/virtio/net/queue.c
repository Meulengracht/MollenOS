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
 * Packet queue setup, submission, and completion.
 * 
 */

#include "virtio-net.h"
#include <os/syslog.h>
#include <io.h>
#include <stddef.h>
#include <string.h>

// QEMU and the common library allow 256 entries, so a full receive pool of the
// client fits.
_Static_assert(ETHERNET_SLOTS <= VIRTIO_NET_QUEUE_SIZE, "the receive queue must hold a full pool of slots");

/**
 * @brief Check that every slot of the client's receive pool fits in the queue.
 *
 * Queue creation can reduce the requested size to fit the device's limit. The
 * client posts all of its slots, and gives the session up when the queue
 * refuses them. So a queue that is too small is refused here, with a clear
 * reason.
 *
 * @param device Device whose receive queue was just created.
 * @return OS_EOK when the queue is large enough, otherwise an error.
 */
static oserr_t
__CheckReceiveCapacity(
    _In_ VirtioNetDevice_t* device)
{
    uuid_t                    deviceId = device->BusDevice->Base.Id;
    struct EthernetPoolMemory pool;
    VirtioQueueStats_t        stats;
    oserr_t                   status;

    status = EthernetPoolMemory(&device->Adapter, true, &pool);
    if (status != OS_EOK) {
        ERROR("virtio-net %u: the session has no receive pool: %u", deviceId, status);
        return status;
    }

    status = VirtioSplitQueueGetStats(device->ReceiveQueue, &stats);
    if (status != OS_EOK) {
        ERROR("virtio-net %u: reading the size of the receive queue failed: %u", deviceId, status);
        return status;
    }

    if (stats.QueueSize < pool.SlotCount) {
        ERROR("virtio-net %u: the receive queue of the device has %u entries, too few for the %u slots of the client",
            deviceId, stats.QueueSize, pool.SlotCount);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

/**
 * @brief Check that the device still offers the checksums that the session uses.
 *
 * The session selected them when it was opened. The features are negotiated
 * again for each session, and a device may offer less then.
 */
static bool
__OffersSessionFeatures(
    _In_ const VirtioNetDevice_t* device)
{
    const uint64_t checksums[] = {CTT_NETADAPTER_FEATURE_TX_CHECKSUM, CTT_NETADAPTER_FEATURE_RX_CHECKSUM};
    uint64_t       offered = VirtioNetChecksumFeatures(device->Features);

    for (size_t i = 0; i < sizeof(checksums) / sizeof(checksums[0]); ++i) {
        if (EthernetFeatureEnabled(&device->Adapter, checksums[i]) && !(offered & checksums[i])) {
            return false;
        }
    }
    return true;
}

oserr_t
VirtioNetQueuesPrepare(
    _In_ EthernetDevice_t* adapter)
{
    VirtioNetDevice_t* device = adapter->Controller;
    uuid_t             deviceId = device->BusDevice->Base.Id;
    oserr_t            status;

    // This resets the device, so nothing of an earlier session is left in it.
    status = VirtioPciNegotiateFeatures(
        &device->Transport,
        VIRTIO_NET_FEATURES_WANTED,
        VIRTIO_NET_FEATURES_REQUIRED,
        &device->Features
    );
    if (status != OS_EOK) {
        ERROR("virtio-net %u: negotiating the features for a session failed: %u", deviceId, status);
        return status;
    }

    if (!__OffersSessionFeatures(device)) {
        ERROR("virtio-net %u: the device dropped a checksum feature the session uses", deviceId);
        return OS_ENOTSUPPORTED;
    }

    // A stopped device reports no link change, so look for one here.
    // VirtioNetReadLink logs its own failure.
    status = EthernetReadConfiguration(adapter);
    if (status != OS_EOK) {
        return status;
    }

    // VirtioSplitQueueCreate logs its own failure.
    status = VirtioSplitQueueCreate(
        &device->Transport,
        0,
        VIRTIO_NET_QUEUE_SIZE,
        &device->ReceiveQueue
    );
    if (status != OS_EOK) {
        return status;
    }

    status = __CheckReceiveCapacity(device);
    if (status != OS_EOK) {
        return status;
    }

    status = VirtioSplitQueueCreate(
        &device->Transport,
        1,
        VIRTIO_NET_QUEUE_SIZE,
        &device->TransmitQueue
    );
    if (status != OS_EOK) {
        return status;
    }
    device->QueueState = VIRTIO_NET_QUEUES_PREPARED;
    return OS_EOK;
}

/**
 * @brief Tell the device once about the slots that were added to a queue since
 * the last notification. Does nothing when none was added.
 *
 * A failed notification may still have reached the device, so the slots stay in
 * the queue. The caller must fault the session, and the stop gives them back.
 */
static oserr_t
__NotifyQueue(
    _In_ VirtioNetDevice_t* device,
    _In_ bool               receive)
{
    oserr_t status;

    status = VirtioSplitQueueNotify(receive ? device->ReceiveQueue : device->TransmitQueue);
    if (status != OS_EOK) {
        ERROR("virtio-net %u: notifying the device about the %s queue failed: %u",
            device->BusDevice->Base.Id, receive ? "receive" : "transmit", status);
    }
    return status;
}

oserr_t
VirtioNetQueuesStart(
    _In_ EthernetDevice_t* adapter)
{
    VirtioNetDevice_t* device = adapter->Controller;
    oserr_t            status;

    // This sets DRIVER_OK. The device uses no queue before.
    status = VirtioPciFinishInitialization(&device->Transport);
    if (status != OS_EOK) {
        ERROR("virtio-net %u: starting the device failed: %u", device->BusDevice->Base.Id, status);
        return status;
    }
    device->QueueState = VIRTIO_NET_QUEUES_RUNNING;

    // The slots posted before the start are in the receive queue, but the device
    // was not told. A notification is not allowed before DRIVER_OK. The common
    // code faults the session when this fails.
    return __NotifyQueue(device, true);
}

/**
 * @brief Empty and destroy one queue of a device that has been reset.
 *
 * The common code cancels every packet slot that is still pending, so the
 * slots that come out of the queue need no result here.
 */
static oserr_t
__ReleaseQueue(
    _In_    VirtioNetDevice_t*   device,
    _InOut_ VirtioSplitQueue_t** queue)
{
    uuid_t                  deviceId = device->BusDevice->Base.Id;
    VirtioQueueCompletion_t completion;
    oserr_t                 status;

    if (*queue == NULL) {
        return OS_EOK;
    }

    do {
        status = VirtioSplitQueueAbort(*queue, &completion);
    } while (status == OS_EOK);

    if (status != OS_ENOENT) {
        ERROR("virtio-net %u: taking the packets out of a queue failed: %u", deviceId, status);
        return status;
    }

    status = VirtioSplitQueueDestroy(*queue);
    if (status != OS_EOK) {
        ERROR("virtio-net %u: destroying a queue failed: %u", deviceId, status);
        return status;
    }
    *queue = NULL;
    return OS_EOK;
}

oserr_t
VirtioNetQueuesStop(
    _In_ EthernetDevice_t* adapter)
{
    VirtioNetDevice_t* device = adapter->Controller;
    oserr_t            status;

    // Creation can fail before the transport is set up, and there is nothing to
    // stop then. A transport that is being released can no longer be reached.
    // Both of its queues were destroyed before that began.
    if (device->Transport.Device == NULL || device->Transport.Closing) {
        return OS_EOK;
    }

    // The state is kept on failure, since the device may still use the slots.
    // VirtioPciReset logs its own failure.
    status = VirtioPciReset(&device->Transport);
    if (status != OS_EOK) {
        return status;
    }
    device->QueueState = VIRTIO_NET_QUEUES_STOPPED;

    status = __ReleaseQueue(device, &device->ReceiveQueue);
    if (status != OS_EOK) {
        return status;
    }
    return __ReleaseQueue(device, &device->TransmitQueue);
}

/**
 * @brief Write the Virtio header in front of a frame to send, and zeros behind
 * a frame that is shorter than the Ethernet minimum.
 *
 * Both lie in the client's slot and may hold bytes of an earlier packet, so
 * every byte that the device reads is written here. The header asks for a
 * checksum when the client did. Admission checked that request against the
 * frame and the session's features, and that the slot has room for the header
 * and the padding. The device works out a UDP zero result by itself.
 *
 * @param slot Transmit slot whose DMA transfer has not begun.
 * @return Length of the frame with its padding.
 */
static uint32_t
__PrepareTransmit(
    _In_ EthernetSlot_t* slot)
{
    VirtioNetHeader_t         header = { 0 };
    struct EthernetTxChecksum checksum;
    uint8_t*                  frame = EthernetPacketBytes(slot);
    uint32_t                  length = EthernetPacketLength(slot);

    if (EthernetPacketTxChecksum(slot, &checksum)) {
        header.Flags = VIRTIO_NET_HDR_F_NEEDS_CSUM;
        header.ChecksumStart = checksum.Start;
        header.ChecksumOffset = checksum.Offset;
    }
    memcpy(frame - sizeof(header), &header, sizeof(header));

    if (length < ETHERNET_MIN_FRAME_SIZE) {
        memset(frame + length, 0, ETHERNET_MIN_FRAME_SIZE - length);
        length = ETHERNET_MIN_FRAME_SIZE;
    }
    return length;
}

oserr_t
VirtioNetQueuePacket(
    _In_ EthernetDevice_t* adapter,
    _In_ EthernetSlot_t*   slot)
{
    VirtioNetDevice_t*  device = adapter->Controller;
    uuid_t              deviceId = device->BusDevice->Base.Id;
    bool                receive = EthernetPacketIsReceive(slot);
    uint32_t            length = sizeof(VirtioNetHeader_t);
    VirtioQueueBuffer_t buffer = { 0 };
    oserr_t             status;
    oserr_t             endStatus;

    // The common code asks for nothing else. Without this check a frame could
    // be handed over while the device is not started.
    if (device->QueueState == VIRTIO_NET_QUEUES_STOPPED ||
        (!receive && device->QueueState != VIRTIO_NET_QUEUES_RUNNING)) {
        WARNING("virtio-net %u: refusing a %s packet in queue state %u",
            deviceId, receive ? "receive" : "transmit", device->QueueState);
        return OS_EBUSY;
    }

    if (receive) {
        length += ETHERNET_FRAME_SIZE;
    } else {
        length += __PrepareTransmit(slot);
    }

    status = EthernetPacketBeginDma(slot, sizeof(VirtioNetHeader_t), length, &buffer.Address);
    if (status != OS_EOK) {
        ERROR("virtio-net %u: giving a packet slot to the device failed: %u", deviceId, status);
        return status;
    }
    buffer.Length = length;
    buffer.Flags = receive ? VIRTIO_SPLIT_DESC_F_WRITE : 0;

    // The device is told about the packet later, together with the others of the
    // batch or the poll.
    status = VirtioSplitQueuePublish(
        receive ? device->ReceiveQueue : device->TransmitQueue,
        &buffer,
        1,
        slot,
        NULL
    );
    if (status != OS_EOK) {
        // A full queue is part of normal use. Anything else is an error.
        if (status != OS_EBUSY) {
            ERROR("virtio-net %u: queueing a %s packet failed: %u",
                deviceId, receive ? "receive" : "transmit", status);
        }

        // No descriptor of the packet reached the queue. End DMA before
        // rejecting the packet. If that fails, keep the slot accepted so a stop
        // can finish cleanup.
        endStatus = EthernetPacketEndDma(slot, 0);
        if (endStatus != OS_EOK) {
            ERROR("virtio-net %u: taking back a packet slot that was not queued failed: %u", deviceId, endStatus);
            return OS_EINPROGRESS;
        }
    }
    return status;
}

void
VirtioNetBatchEnd(
    _In_ EthernetDevice_t* adapter)
{
    VirtioNetDevice_t* device = adapter->Controller;
    oserr_t            status;

    // Slots that are posted before the start wait for the notification of
    // VirtioNetQueuesStart.
    if (device->QueueState != VIRTIO_NET_QUEUES_RUNNING) {
        return;
    }

    // A batch has packets of one direction. The queue of the other one has
    // nothing new.
    status = __NotifyQueue(device, true);
    if (status != OS_EOK) {
        EthernetFault(adapter, status);
    }

    status = __NotifyQueue(device, false);
    if (status != OS_EOK) {
        EthernetFault(adapter, status);
    }
}

/**
 * @brief Check the destination address of an incoming frame.
 *
 * Accept this adapter's MAC address and broadcasts. Other destinations are
 * outside the session's receive filter.
 *
 * @param device Adapter whose address is accepted.
 * @param frame Beginning of the incoming Ethernet frame.
 * @return True when the frame should be accepted.
 */
static bool
__AcceptDestination(
    _In_ VirtioNetDevice_t* device,
    _In_ const uint8_t*     frame)
{
    bool broadcast = true;

    for (int i = 0; i < 6; ++i) {
        broadcast &= frame[i] == 0xff;
    }
    return broadcast || !memcmp(frame, device->Mac, sizeof(device->Mac));
}

/**
 * @brief Checks the received frame length and VirtIO header.
 *
 * Frames must contain a complete Ethernet header and fit the receive buffer.
 * Each frame must use one receive buffer and require no extra processing.
 * Some devices report zero buffers for a single frame, so accept that value too.
 *
 * @param header Header reported with the received frame.
 * @param length Total received length, including the VirtIO header.
 * @return True when the header and frame length are safe to deliver.
 */
static bool
__IsValidReceiveCompletion(
    _In_ const VirtioNetDevice_t* device,
    _In_ const VirtioNetHeader_t* header,
    _In_ uint32_t                 length)
{
    const uint8_t checksumFlags = VIRTIO_NET_HDR_F_NEEDS_CSUM | VIRTIO_NET_HDR_F_DATA_VALID;
    uint32_t      frameLength = length - sizeof(*header);

    // Reject truncated Ethernet frames and lengths beyond the receive buffer.
    if (length < sizeof(*header) + ETHERNET_HEADER_SIZE ||
        length > sizeof(*header) + ETHERNET_FRAME_SIZE) {
        return false;
    }

    // No segmentation offload was negotiated. Checksum flags need the
    // checksum feature, and a checksum to fill must lie within the frame.
    if (header->GsoType || (header->Flags & ~checksumFlags)) {
        return false;
    }
    if (header->Flags && !(device->Features & VIRTIO_NET_F_GUEST_CSUM)) {
        return false;
    }
    if ((header->Flags & VIRTIO_NET_HDR_F_NEEDS_CSUM) &&
        (header->ChecksumStart < ETHERNET_HEADER_SIZE ||
         (uint32_t)header->ChecksumStart + header->ChecksumOffset + 2U > frameLength)) {
        return false;
    }

    // More than one buffer would describe data this queue did not provide.
    if (header->NumBuffers > 1) {
        return false;
    }
    return true;
}

/**
 * @brief Fill the checksum of a received frame that the device handed over
 * with only the pseudo-header sum in place (VIRTIO_NET_HDR_F_NEEDS_CSUM).
 * Sums every byte from ChecksumStart to the end of the frame, that field
 * included, in network-order 16-bit words and stores the inverted result.
 * As in Linux, a zero result is stored as 0xFFFF, which is the same value in
 * one's complement and is required for UDP.
 */
static void
__FillReceiveChecksum(
    _In_ uint8_t*                 frame,
    _In_ uint32_t                 length,
    _In_ const VirtioNetHeader_t* header)
{
    uint32_t start = header->ChecksumStart;
    uint8_t* field = frame + start + header->ChecksumOffset;
    uint64_t sum = 0;
    uint32_t i;
    uint16_t result;

    for (i = start; i + 1 < length; i += 2) {
        sum += (uint32_t)frame[i] << 8 | frame[i + 1];
    }
    if (i < length) {
        sum += (uint32_t)frame[i] << 8;
    }
    while (sum >> 16) {
        sum = (sum & 0xffff) + (sum >> 16);
    }

    result = (uint16_t)~sum;
    if (result == 0) {
        result = 0xffff;
    }
    field[0] = (uint8_t)(result >> 8);
    field[1] = (uint8_t)result;
}

/**
 * @brief Check and finish one received packet.
 *
 * Reject malformed frames and requeue slots for unwanted destinations.
 * If requeueing returns OS_EINPROGRESS, report a fault and stop this polling
 * pass. Stop or close handles cleanup.
 *
 * @param device Device with the receive queue and session.
 * @param slot Slot associated with the completed frame.
 * @param completion Result reported for this frame.
 * @return True to continue polling, false when polling must stop.
 */
static bool
__HandleReceiveCompletion(
    _InOut_ VirtioNetDevice_t*             device,
    _InOut_ EthernetSlot_t*                slot,
    _In_    const VirtioQueueCompletion_t* completion)
{
    EthernetDevice_t*         adapter = &device->Adapter;
    struct EthernetRxChecksum checksum = { 0 };
    VirtioNetHeader_t         header;
    uint8_t*                  frame = EthernetPacketBytes(slot);
    oserr_t                   status;
    uint32_t                  length;

    // The client can write to the slot at any time. Copy the header once and
    // use the copy, so that what was checked is also what is used.
    memcpy(&header, frame - sizeof(header), sizeof(header));
    if (!__IsValidReceiveCompletion(device, &header, completion->Length)) {
        EthernetComplete(adapter, slot, OS_EPROTOCOL, 0);
        return true;
    }

    length = completion->Length - sizeof(header);
    if (__AcceptDestination(device, frame)) {
        // A frame from the host's own stack may still need its checksum. The
        // frame is completed here, whether or not the client wants results.
        if (header.Flags & VIRTIO_NET_HDR_F_NEEDS_CSUM) {
            __FillReceiveChecksum(frame, length, &header);
        }
        if (header.Flags) {
            checksum.Flags = CTT_NETADAPTER_COMPLETION_FLAG_RX_CHECKSUM_VERIFIED;
        }
        EthernetCompleteReceive(adapter, slot, length, &checksum);
        return true;
    }

    EthernetReportReceiveDrop(adapter, EthernetReceiveFiltered);

    // Requeue the slot for another frame without reporting this one to the client.
    status = VirtioNetQueuePacket(adapter, slot);
    if (status == OS_EOK) {
        return true;
    }
    if (status == OS_EINPROGRESS) {
        EthernetFault(adapter, status);
        return false;
    }

    EthernetComplete(adapter, slot, status, 0);
    return true;
}

/**
 * @brief Handle completed packets from one device queue.
 *
 * Check received packets before delivery and requeue slots for unwanted
 * destinations. Process at most VIRTIO_NET_POLL_BUDGET completions per call so
 * other device work can run between batches.
 *
 * @param device Device with the queue and packet slots.
 * @param queue Queue whose completed packets should be handled.
 * @param receive True for received packets, false for transmitted packets.
 */
static void
__PollQueue(
    _InOut_ VirtioNetDevice_t* device,
    _In_ VirtioSplitQueue_t*   queue,
    _In_ bool                  receive)
{
    EthernetDevice_t* adapter = &device->Adapter;
    uuid_t            deviceId = device->BusDevice->Base.Id;
    unsigned int      signal = 1;

    for (unsigned budget = 0; budget < VIRTIO_NET_POLL_BUDGET; ++budget) {
        VirtioQueueCompletion_t completion;
        EthernetSlot_t*         slot;
        oserr_t                 status;

        status = VirtioSplitQueuePoll(queue, &completion);
        if (status == OS_ENOENT) {
            return;
        }
        if (status != OS_EOK) {
            ERROR("virtio-net %u: reading the results of the %s queue failed: %u",
                deviceId, receive ? "receive" : "transmit", status);
            EthernetFault(adapter, status);
            return;
        }

        slot = completion.Context;

        // Received bytes may need copying from a staging buffer or cache updates.
        // Finish DMA for the checked length before reading the frame or reporting
        // completion to the client. The device counts the Virtio header, and the
        // transfer starts with it, so the length is passed on as it is.
        status = EthernetPacketEndDma(
            slot,
            receive && completion.Length <= sizeof(VirtioNetHeader_t) + ETHERNET_FRAME_SIZE
                ? completion.Length : 0
        );
        if (status != OS_EOK) {
            // The queue holds the slot no more, so it gets its result here. The
            // common code ends the transfer before the slot is used again.
            ERROR("virtio-net %u: taking a packet slot back from the device failed: %u", deviceId, status);
            EthernetComplete(adapter, slot, status, 0);
            EthernetFault(adapter, status);
            return;
        }
        if (receive) {
            if (!__HandleReceiveCompletion(device, slot, &completion)) {
                return;
            }
            continue;
        }

        if (completion.Length != 0) {
            EthernetComplete(adapter, slot, OS_EPROTOCOL, 0);
            continue;
        }
        EthernetComplete(adapter, slot, OS_EOK, EthernetPacketLength(slot));
    }

    // Schedule another pass in case more packets are ready. Other device work
    // can run between batches, including when every received frame is dropped.
    atomic_fetch_or(&device->InterruptResource.PendingStatus, VIRTIO_ISR_QUEUE_INTERRUPT);
    if (write(device->EventDescriptor, &signal, sizeof(signal)) != sizeof(signal)) {
        WARNING("virtio-net %u: signaling another pass over the queues failed", deviceId);
    }
}

void
VirtioNetPoll(
    _In_ EthernetDevice_t* adapter)
{
    VirtioNetDevice_t* device = adapter->Controller;
    oserr_t            status;

    if (device->QueueState != VIRTIO_NET_QUEUES_RUNNING) {
        return;
    }

    __PollQueue(device, device->ReceiveQueue, true);

    // The slots of dropped frames are in the queue again. Tell the device about
    // all of them at once.
    status = __NotifyQueue(device, true);
    if (status != OS_EOK) {
        EthernetFault(adapter, status);
    }
    __PollQueue(device, device->TransmitQueue, false);
}
