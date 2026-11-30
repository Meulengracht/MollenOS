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
#include <ddk/utils.h>
#include <io.h>
#include <stddef.h>
#include <string.h>

/**
 * @brief Find the maximum descriptor count for one packet in a pool.
 *
 * A packet can start anywhere in its slot, so count all mapped segments in
 * each slot. Allow one descriptor for the private header and, for transmit
 * packets, one for short-frame padding.
 *
 * @param device Device with the registered pool.
 * @param direction Direction of the pool to inspect.
 * @return Descriptor bound for one packet, or 0 if no such pool is mapped.
 */
static size_t
__PacketDescriptorBound(
    _In_ VirtioNetDevice_t*            device,
    _In_ enum ctt_netadapter_direction direction)
{
    for (uint32_t p = 0; p < device->Session.PoolCount; ++p) {
        VirtioNetPool_t* pool = &device->Session.Pools[p];
        size_t           worst = 0;

        if (!pool->Mapped || pool->Description.direction != direction) {
            continue;
        }

        for (uint32_t s = 0; s < pool->Description.slot_count; ++s) {
            uint32_t segments;

            (void)DMAMappingSegments(pool->Slots[s].Mapping, &segments);
            if (segments > worst) {
                worst = segments;
            }
        }

        // Submission rejects packets that need more than 34 data descriptors.
        if (worst > 34) {
            worst = 34;
        }
        worst++;
        if (direction == CTT_NETADAPTER_DIRECTION_TX) {
            worst++;
        }
        return worst;
    }
    return 0;
}

/**
 * @brief Check that the created queue has enough descriptors for this run.
 *
 * Queue creation can reduce the requested size to fit the device's limit.
 * Reject smaller queues here, since startup requires enough space for the
 * initial packets.
 *
 * @param queue Queue that was just created.
 * @param required Number of descriptors the run needs at once.
 * @return OS_EOK when the queue is large enough, otherwise an error.
 */
static oserr_t
__CheckQueueCapacity(
    _In_ VirtioSplitQueue_t* queue,
    _In_ size_t              required)
{
    VirtioQueueStats_t stats;
    oserr_t            status;

    status = VirtioSplitQueueGetStats(queue, &stats);
    if (status != OS_EOK) {
        return status;
    }
    if (stats.QueueSize < required) {
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

/**
 * @brief Prepare the packet queues for a new device run.
 *
 * Negotiate features and read the device configuration before creating the
 * queues. Startup sets DRIVER_OK once the rest of the run is ready.
 *
 * @param device Device whose packet queues are being prepared.
 * @return OS_EOK on success, or the first error that prevents preparation.
 */
oserr_t
VirtioNetQueuesPrepare(
    _InOut_ VirtioNetDevice_t* device)
{
    oserr_t status;

    status = VirtioPciNegotiateFeatures(
        &device->Transport,
        VIRTIO_NET_FEATURES_WANTED,
        VIRTIO_NET_FEATURES_REQUIRED,
        &device->Features
    );
    if (status != OS_EOK) {
        return status;
    }

    // The session may use a checksum offload that the device offered when it
    // was set up. A device that no longer offers it cannot run this session.
    if (device->Session.Features & ~VirtioNetChecksumFeatures(device->Features)) {
        ERROR("VirtioNetQueuesPrepare: the device dropped a checksum feature the session uses");
        return OS_ENOTSUPPORTED;
    }

    status = VirtioNetReadConfiguration(device);
    if (status != OS_EOK) {
        return status;
    }

    status = VirtioSplitQueueCreate(
        &device->Transport,
        0,
        VIRTIO_NET_QUEUE_SIZE,
        &device->ReceiveQueue
    );
    if (status != OS_EOK) {
        return status;
    }

    // Start waits for min_rx_slots receive packets to be queued at once.
    status = __CheckQueueCapacity(
        device->ReceiveQueue,
        __PacketDescriptorBound(
            device,
            CTT_NETADAPTER_DIRECTION_RX
        ) * device->Info.min_rx_slots
    );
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

    // Leave DRIVER_OK clear until startup has finished preparing this run.
    return __CheckQueueCapacity(
        device->TransmitQueue,
        __PacketDescriptorBound(device, CTT_NETADAPTER_DIRECTION_TX)
    );
}

static oserr_t
__EndPacket(
    _InOut_ VirtioNetSlot_t* slot,
    _In_    size_t           completed)
{
    oserr_t status;

    if (!slot->DmaActive) {
        return OS_EOK;
    }

    // The used entry or a successful reset must confirm that the device has
    // stopped using this slot. If cache updates or copying fail, leave DmaActive
    // set so close can retry cleanup.
    status = DMAEndTransfer(slot->Mapping, completed);
    if (status == OS_EOK) {
        slot->DmaActive = false;
    }
    return status;
}

/**
 * @brief Stop the device and release the queues from its current run.
 *
 * Reset must finish before we free queue memory. Pending packets are completed
 * with OS_ECANCELLED after DMA cleanup, so the client can use their slots again.
 *
 * @param device Device whose queues are being reset.
 * @return OS_EOK on success, or an error if reset or queue cleanup fails.
 */
oserr_t
VirtioNetQueuesReset(
    _InOut_ VirtioNetDevice_t* device)
{
    VirtioQueueCompletion_t completion;
    oserr_t                 status;
    VirtioSplitQueue_t**    queues[] = {
        &device->ReceiveQueue,
        &device->TransmitQueue
    };

    status = VirtioPciReset(&device->Transport);
    if (status != OS_EOK) {
        return status;
    }

    // DMA cleanup may have failed after completion or before submission.
    // Check every slot, including those with no remaining queue entry.
    for (uint32_t p = 0; p < device->Session.PoolCount; p++) {
        for (uint32_t n = 0; n < device->Session.Pools[p].Description.slot_count; n++) {
            VirtioNetSlot_t* slot = &device->Session.Pools[p].Slots[n];
            if (!slot->Owned) {
                continue;
            }

            status = __EndPacket(slot, 0);
            if (status != OS_EOK) {
                return status;
            }
            VirtioNetComplete(device, slot, OS_ECANCELLED, 0);
        }
    }

    for (unsigned int i = 0; i < 2; ++i) {
        if (*queues[i] == NULL) {
            continue;
        }

        while ((status = VirtioSplitQueueAbort(*queues[i], &completion)) == OS_EOK) {
            VirtioNetComplete(device, completion.Context, OS_ECANCELLED, 0);
        }

        if (status != OS_ENOENT) {
            return status;
        }

        status = VirtioSplitQueueDestroy(*queues[i]);
        if (status != OS_EOK) {
            return status;
        }
        *queues[i] = NULL;
    }
    return OS_EOK;
}

/**
 * @brief Ask the device to fill the checksum of a frame to send. Admission
 * checked the request against the frame and the session's features. The
 * device works out a UDP zero result by itself.
 */
static void
__WriteTransmitHeader(
    _In_ VirtioNetDevice_t* device,
    _In_ VirtioNetSlot_t*   slot)
{
    VirtioNetHeader_t header = { 0 };

    if (!(slot->Packet.flags & CTT_NETADAPTER_PACKET_FLAG_TX_CHECKSUM)) {
        return;
    }

    header.Flags = VIRTIO_NET_HDR_F_NEEDS_CSUM;
    header.ChecksumStart = slot->Packet.checksum_start;
    header.ChecksumOffset = slot->Packet.checksum_offset;
    memcpy((char*)DMABufferData(device->Metadata) + slot->MetadataOffset, &header, sizeof(header));
}

/**
 * @brief Submit one packet slot for receiving or sending.
 *
 * The device must be able to write receive slots and read transmit slots.
 * Short Ethernet frames are padded with zeroes to avoid sending old shared
 * memory contents. Completion reports the original frame length.
 *
 * @param device Device that will process the packet.
 * @param slot Packet slot to submit.
 * @return The queue submission result.
 */
oserr_t
VirtioNetQueuePacket(
    _In_ VirtioNetDevice_t* device,
    _In_ VirtioNetSlot_t*   slot)
{
    VirtioNetPool_t*         pool = slot->Pool;
    bool                     receive = pool->Description.direction == CTT_NETADAPTER_DIRECTION_RX;
    VirtioQueueBuffer_t      buffers[36];
    uint16_t                 count = 1;
    uint16_t                 flags = receive ? VIRTIO_SPLIT_DESC_F_WRITE : 0;
    size_t                   remaining = receive ? VIRTIO_NET_FRAME_SIZE : slot->Packet.length;
    size_t                   segmentOffset = slot->Packet.data_offset;
    uint32_t                 index = 0;
    uint32_t                 segmentCount;
    const struct DMASegment* segments;
    uint64_t                 metadata;
    oserr_t                  status;
    
    status = VirtioNetMetadataAddress(device, slot->MetadataOffset, &metadata);
    if (status != OS_EOK) {
        return status;
    }
    
    segments = DMAMappingSegments(slot->Mapping, &segmentCount);
    while (index < segmentCount && segmentOffset >= segments[index].Length) {
        segmentOffset -= segments[index++].Length;
    }

    memset(
        (char*)DMABufferData(device->Metadata) + slot->MetadataOffset,
        0,
        VIRTIO_NET_METADATA_STRIDE
    );
    if (!receive) {
        __WriteTransmitHeader(device, slot);
    }
    buffers[0] = (VirtioQueueBuffer_t) {
        metadata,
        sizeof(VirtioNetHeader_t),
        flags
    };
    
    while (remaining && index < segmentCount && count < 35) {
        const struct DMASegment* segment = &segments[index++];
        size_t   length = segment->Length - segmentOffset;
        
        if (length > remaining) {
            length = remaining;
        }

        buffers[count++] = (VirtioQueueBuffer_t) {
            segment->Address + segmentOffset,
            (uint32_t)length,
            flags
        };
        remaining -= length;
        segmentOffset = 0;
    }
    if (remaining) {
        return OS_ENOTSUPPORTED;
    }

    // Pad short frames from the cleared metadata buffer. Completion still
    // reports the caller's original frame length.
    if (!receive && slot->Packet.length < 60) {
        buffers[count++] = (VirtioQueueBuffer_t) {
            metadata + sizeof(VirtioNetHeader_t),
            60 - slot->Packet.length,
            0
        };
    }

    status = DMABeginTransfer(
        slot->Mapping,
        slot->Packet.data_offset,
        receive ? VIRTIO_NET_FRAME_SIZE : slot->Packet.length,
        SHMWaitNonBlocking,
        NULL
    );
    if (status != OS_EOK) {
        return status;
    }

    slot->DmaActive = true;
    status = VirtioSplitQueueSubmit(
        receive ? device->ReceiveQueue : device->TransmitQueue,
        buffers,
        count,
        slot,
        NULL
    );
    if (status != OS_EOK && status != OS_EINPROGRESS) {
        // Submission failed before any descriptor reached the device. End DMA
        // before rejecting the packet. If that fails, keep the slot accepted
        // so reset can finish cleanup.
        if (__EndPacket(slot, 0) != OS_EOK) {
            return OS_EINPROGRESS;
        }
    }
    return status;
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
    // The session accepts this adapter's MAC address and broadcasts only.
    struct ctt_netadapter_mac* mac = &device->Info.current_mac;
    bool                       broadcast = true;
    const uint8_t              address[] = {
        mac->octet0, mac->octet1, mac->octet2,
        mac->octet3, mac->octet4, mac->octet5
    };
    
    for (int i = 0; i < 6; ++i) {
        broadcast &= frame[i] == 0xff;
    }
    return broadcast || !memcmp(frame, address, sizeof(address));
}

/**
 * @brief Tell the active session that packet processing has failed.
 *
 * Notify the client once. Stop or close must still release the session's
 * packet and queue resources.
 *
 * @param device Device with the affected session.
 * @param status Error that caused the fault.
 */
void
VirtioNetFault(
    _InOut_ VirtioNetDevice_t* device,
    _In_ oserr_t               status)
{
    struct ctt_netadapter_fault fault = { .status = status };

    // Send only the first fault for an active session.
    if (!device->Session.Active || device->Session.Faulted) {
        return;
    }
    device->Session.Faulted = true;

    // Keep the session open. Stop or close handles packet and queue cleanup.
    ctt_netadapter_event_fault_single(
        VirtioNetServer(),
        device->Session.Owner,
        &device->Session.Identity,
        &fault
    );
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
    if (length < sizeof(*header) + 14 ||
        length > sizeof(*header) + VIRTIO_NET_FRAME_SIZE) {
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
        (header->ChecksumStart < 14 ||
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
    _InOut_ VirtioNetSlot_t*               slot,
    _In_    const VirtioQueueCompletion_t* completion)
{
    VirtioNetHeader_t header;
    oserr_t           status;
    uint32_t          length;

    memcpy(
        &header,
        (char*)DMABufferData(device->Metadata) + slot->MetadataOffset,
        sizeof(header)
    );
    if (!__IsValidReceiveCompletion(device, &header, completion->Length)) {
        VirtioNetComplete(device, slot, OS_EPROTOCOL, 0);
        return true;
    }

    length = completion->Length - sizeof(header);
    if (__AcceptDestination(device, VirtioNetPacketBytes(slot))) {
        // A frame from the host's own stack may still need its checksum. The
        // frame is completed here, whether or not the client wants results.
        if (header.Flags & VIRTIO_NET_HDR_F_NEEDS_CSUM) {
            __FillReceiveChecksum(VirtioNetPacketBytes(slot), length, &header);
        }
        VirtioNetCompleteReceive(
            device,
            slot,
            length,
            header.Flags ? CTT_NETADAPTER_COMPLETION_FLAG_RX_CHECKSUM_VERIFIED : 0
        );
        return true;
    }

    device->Session.Counters.rx_dropped++;
    
    // Requeue the slot for another frame without reporting this one to the client.
    status = VirtioNetQueuePacket(device, slot);
    if (status == OS_EOK) {
        return true;
    }
    if (status == OS_EINPROGRESS) {
        VirtioNetFault(device, status);
        return false;
    }

    VirtioNetComplete(device, slot, status, 0);
    return true;
}

/**
 * @brief Handle completed packets from one device queue.
 *
 * Check received packets before delivery and requeue slots for unwanted
 * destinations. Process at most 64 completions per call so other device work
 * can run between batches.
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
    unsigned int signal = 1;

    if (queue == NULL) {
        return;
    }

    for (unsigned budget = 0; budget < 64; ++budget) {
        VirtioQueueCompletion_t completion;
        VirtioNetSlot_t*        slot;
        oserr_t                 status;

        status = VirtioSplitQueuePoll(queue, &completion);
        if (status == OS_ENOENT) {
            return;
        }
        if (status != OS_EOK) {
            VirtioNetFault(device, status);
            return;
        }

        slot = completion.Context;
        
        // Received bytes may need copying from a staging buffer or cache updates.
        // Finish DMA for the checked length before reading the frame or reporting
        // completion to the client.
        status = __EndPacket(
            slot,
            receive && completion.Length >= sizeof(VirtioNetHeader_t) &&
                completion.Length <= sizeof(VirtioNetHeader_t) + VIRTIO_NET_FRAME_SIZE
                ? completion.Length - sizeof(VirtioNetHeader_t) : 0
        );
        if (status != OS_EOK) {
            VirtioNetFault(device, status);
            return;
        }
        if (receive) {
            if (!__HandleReceiveCompletion(device, slot, &completion)) {
                return;
            }
            continue;
        }

        if (completion.Length != 0) {
            VirtioNetComplete(device, slot, OS_EPROTOCOL, 0);
            continue;
        }
        VirtioNetComplete(device, slot, OS_EOK, slot->Packet.length);
    }

    // Schedule another pass in case more packets are ready. Other device work
    // can run between batches, including when every received frame is dropped.
    atomic_fetch_or(&device->InterruptResource.PendingStatus, VIRTIO_ISR_QUEUE_INTERRUPT);
    (void)write(device->EventDescriptor, &signal, sizeof(signal));
}

/**
 * @brief Process ready packet work for a running session.
 *
 * Requires an active, running session. Poll both queues and send one progress
 * update for the newly completed packets.
 *
 * @param device Device whose running session is being serviced.
 */
void
VirtioNetPoll(
    _InOut_ VirtioNetDevice_t* device)
{
    uint64_t before;

    // Only an active, running session may report packet completions.
    if (!device->Session.Active || device->Session.State != VIRTIO_NET_RUNNING) {
        return;
    }

    before = device->Session.Progress.highest_completion_sequence;
    __PollQueue(device, device->ReceiveQueue, true);
    __PollQueue(device, device->TransmitQueue, false);
    VirtioNetPushCompletions(device, before);
}
