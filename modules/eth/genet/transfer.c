/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * Frame transfer through the running ring 16 queues. See transfer.h.
 */

#include <os/barrier.h>
#include <ddk/utils.h>
#include <string.h>

#include "genet.h"

// Byte offset of the EtherType field in an Ethernet frame. It follows the
// destination and source addresses and is stored high byte first.
#define GENET_ETHERTYPE_OFFSET (2U * GENET_MAC_ADDRESS_SIZE)

static const uint8_t g_broadcastAddress[GENET_MAC_ADDRESS_SIZE] = {255, 255, 255, 255, 255, 255};

/**
 * Read the EtherType of a frame, for the diagnostic log. The frame must hold
 * a complete Ethernet header.
 */
static inline uint32_t
__FrameEtherType(
    _In_ const uint8_t* frame)
{
    return (uint32_t)frame[GENET_ETHERTYPE_OFFSET] << 8 | frame[GENET_ETHERTYPE_OFFSET + 1];
}

/**
 * Fill the status block in front of a frame to send. The block is all zero
 * unless the client asked for a checksum, in which case its checksum word
 * tells the card where to sum and where to put the result.
 * @return true if the descriptor must ask the card to use the checksum word.
 */
static bool
__WriteTransmitStatus(
    _In_ const EthernetSlot_t* slot,
    _In_ uint8_t*              frame)
{
    struct EthernetTxChecksum checksum;
    uint8_t*                  block = frame - GENET_TX_STATUS_SIZE;
    uint32_t                  word;

    memset(block, 0, GENET_TX_STATUS_SIZE);
    if (!EthernetPacketTxChecksum(slot, &checksum)) {
        return false;
    }

    // Admission keeps both offsets within the frame, which is far below the
    // 15 bits each field holds.
    word = ((uint32_t)checksum.Start << GENET_TX_CHECKSUM_START_SHIFT) |
           (((uint32_t)checksum.Start + checksum.Offset) & GENET_TX_CHECKSUM_FIELD_MASK) |
           GENET_TX_CHECKSUM_VALID;
    if (checksum.Udp) {
        word |= GENET_TX_CHECKSUM_UDP;
    }
    memcpy(block + GENET_STATUS_TX_CHECKSUM, &word, sizeof(word));
    return true;
}

/**
 * Put a receive slot on the waiting list. The card writes the status block
 * at the start of the buffer, which must keep the RX buffer alignment. The
 * CPU address has the same offset within its page as the device address.
 */
static oserr_t
__PostReceive(
    _In_ GenetController_t* controller,
    _In_ EthernetSlot_t*    slot)
{
    GenetPostedReceiveSlots_t* posted = &controller->Queues.Receive.PostedSlots;
    uintptr_t                  buffer = (uintptr_t)EthernetPacketBytes(slot) - GENET_RX_PREFIX;

    if (!EthernetPacketHasDma(slot) || buffer & (GENET_RX_BUFFER_ALIGNMENT - 1)) {
        return OS_EINVALPARAMS;
    }
    if (posted->Count == ETHERNET_SLOTS) {
        return OS_EBUSY;
    }
    posted->Slots[(posted->Head + posted->Count) % ETHERNET_SLOTS] = slot;
    posted->Count++;
    return OS_EOK;
}

oserr_t
GenetTransferSubmit(
    _In_ EthernetDevice_t* device,
    _In_ EthernetSlot_t*   slot)
{
    GenetController_t*    controller = device->Controller;
    GenetTransmitQueue_t* transmit = &controller->Queues.Transmit;
    uint8_t*              frame;
    uint64_t              address;
    uint32_t              flags;
    uint32_t              index;
    uint32_t              length;
    uint32_t              packetLength;
    oserr_t               status;

    // A receive slot only waits here until a descriptor is free for it.
    if (EthernetPacketIsReceive(slot)) {
        return __PostReceive(controller, slot);
    }

    if ((uint16_t)(transmit->Producer - transmit->Consumer) == GENET_RING_COUNT) {
        return OS_EBUSY;
    }

    // The card reads the frame from the client slot, with the status block
    // in the headroom in front of it. A frame below the minimum size is
    // padded with zeros within the slot, so no old bytes go out on the wire.
    frame = EthernetPacketBytes(slot);
    packetLength = EthernetPacketLength(slot);
    length = packetLength < ETHERNET_MIN_FRAME_SIZE ? ETHERNET_MIN_FRAME_SIZE : packetLength;
    if (!EthernetPacketHasDma(slot) || length > EthernetPacketSpace(slot)) {
        return OS_EINVALPARAMS;
    }
    memset(frame + packetLength, 0, length - packetLength);

    flags = (length + GENET_TX_STATUS_SIZE) << GENET_DESCRIPTOR_LENGTH_SHIFT | GENET_PACKET_FLAGS |
            GENET_TX_QUEUE_TAG_DEFAULT | GENET_TX_APPEND_CRC;
    if (__WriteTransmitStatus(slot, frame)) {
        flags |= GENET_TX_DO_CHECKSUM;
    }

    status = EthernetPacketBeginDma(slot, GENET_TX_STATUS_SIZE, length + GENET_TX_STATUS_SIZE, &address);
    if (status != OS_EOK) {
        ERROR("GENET: giving a TX slot to the card failed: %u", status);
        return status;
    }

    index = transmit->Producer % GENET_RING_COUNT;
    status = GenetQueuesWriteDescriptor(controller, GENET_TX_DESCRIPTORS, index, address, flags);
    if (status != OS_EOK) {
        // The producer index has not moved, so the card never looks at this
        // descriptor. The slot is taken back and stays unused. If that fails
        // as well, the common code tries again when it releases the pool.
        ERROR("GENET: writing TX descriptor %u failed: %u", index, status);
        if (EthernetPacketEndDma(slot, 0) != OS_EOK) {
            ERROR("GENET: taking the TX slot of descriptor %u back failed", index);
        }
        return status;
    }

    // A frame queued on an empty ring starts the stall clock. On a busy ring
    // the clock runs from the last finished frame.
    if (transmit->Producer == transmit->Consumer) {
        transmit->ProgressAt = DDKGetTimeMs(OSTimeSource_MONOTONIC);
    }
    transmit->Slots[index] = slot;
    transmit->Producer++;
    dma_mb();

    status = GenetRegisterWrite(
        &controller->Registers,
        GENET_TX_RING + GENET_RING_SOFTWARE_INDEX,
        (uint16_t)(transmit->Producer + transmit->HardwareBase)
    );
    if (status != OS_EOK) {
        // The producer write may have reached the card even though the access
        // reported a failure. The caller cannot tell, so it gets OS_EINPROGRESS.
        ERROR("GENET: writing the TX producer index failed (%u), the frame may still be sent", status);
        return OS_EINPROGRESS;
    }

    GenetLogPacket(controller, GENET_EVENT_TX_QUEUED, length, __FrameEtherType(frame));
    return OS_EOK;
}

/**
 * Check the destination address in software as well. The hardware filters
 * are the only ones set up, and this guards against a frame slipping through.
 */
static bool
__AddressedToUs(
    _In_ GenetController_t* controller,
    _In_ const uint8_t*     frame)
{
    return !memcmp(frame, controller->Mac, GENET_MAC_ADDRESS_SIZE) ||
           !memcmp(frame, g_broadcastAddress, GENET_MAC_ADDRESS_SIZE);
}

/**
 * Read the checksum result from the status block the card wrote in front of
 * a frame. A sum of zero means the card computed none.
 */
static void
__ReadReceiveChecksum(
    _In_  const uint8_t*             buffer,
    _Out_ struct EthernetRxChecksum* checksum)
{
    uint32_t word;

    memcpy(&word, buffer + GENET_STATUS_RX_CHECKSUM, sizeof(word));
    checksum->Sum = (uint16_t)(word & GENET_STATUS_RX_CHECKSUM_MASK);
    checksum->Flags = checksum->Sum ? CTT_NETADAPTER_COMPLETION_FLAG_RX_CHECKSUM_COMPLETE : 0;
}

/**
 * Copy one good frame from a private buffer into the oldest waiting client
 * slot. The frame is dropped and counted if it is not addressed to us, or if
 * no slot is waiting.
 */
static void
__ReceiveCopy(
    _In_ EthernetDevice_t* device,
    _In_ const uint8_t*    buffer,
    _In_ uint32_t          length)
{
    GenetController_t*         controller = device->Controller;
    GenetPostedReceiveSlots_t* posted = &controller->Queues.Receive.PostedSlots;
    const uint8_t*             frame = buffer + GENET_RX_PREFIX;
    struct EthernetRxChecksum  checksum;
    EthernetSlot_t*            slot;

    if (!__AddressedToUs(controller, frame)) {
        GenetLogPacket(controller, GENET_EVENT_RX_REJECTED, length, 0);
        EthernetReportReceiveDrop(device, EthernetReceiveFiltered);
        return;
    }

    if (!posted->Count) {
        GenetLogPacket(controller, GENET_EVENT_RX_NO_BUFFER, length, 0);
        EthernetReportReceiveDrop(device, EthernetReceiveNoBuffer);
        return;
    }

    slot = posted->Slots[posted->Head];
    posted->Slots[posted->Head] = NULL;
    posted->Head = (posted->Head + 1) % ETHERNET_SLOTS;
    posted->Count--;
    memcpy(EthernetPacketBytes(slot), frame, length);
    __ReadReceiveChecksum(buffer, &checksum);
    GenetLogPacket(controller, GENET_EVENT_RX_DELIVERED, length, __FrameEtherType(frame));
    EthernetCompleteReceive(device, slot, length, &checksum);
}

static oserr_t
__PollTransmit(
    _In_ EthernetDevice_t* device)
{
    GenetController_t*    controller = device->Controller;
    GenetTransmitQueue_t* transmit = &controller->Queues.Transmit;
    EthernetSlot_t*       slot;
    uint32_t              hardwareIndex;
    uint16_t              completed;
    uint16_t              count;
    uint32_t              index;
    uint32_t              length;
    uint64_t              now;

    hardwareIndex = GenetRegisterRead(
        &controller->Registers,
        GENET_TX_RING + GENET_RING_HARDWARE_INDEX
    );
    completed = (uint16_t)((hardwareIndex & GENET_RING_INDEX_MASK) - transmit->HardwareBase);

    // The card cannot finish more descriptors than we have handed to it.
    count = (uint16_t)(completed - transmit->Consumer);
    if (count > (uint16_t)(transmit->Producer - transmit->Consumer)) {
        ERROR("GENET: the TX ring index %u is %u frames ahead, more than were queued", completed, count);
        return OS_EPROTOCOL;
    }
    dma_mb();

    for (unsigned i = 0; i < count; i++) {
        index = transmit->Consumer % GENET_RING_COUNT;
        slot = transmit->Slots[index];
        transmit->Slots[index] = NULL;
        transmit->Consumer++;
        length = EthernetPacketLength(slot);
        GenetLogPacket(controller, GENET_EVENT_TX_COMPLETED, length, 0);
        EthernetComplete(device, slot, OS_EOK, length);
    }

    // Finished frames, and a down link, restart the stall clock. With the link
    // down the MAC keeps sending, so the ring should still drain, but nobody
    // has confirmed on a Pi 4 how fast it does that. A pulled cable must not
    // fault the session, so the stall check only counts time with the link up.
    now = DDKGetTimeMs(OSTimeSource_MONOTONIC);
    if (count != 0 || !controller->Link.Applied.Carrier) {
        transmit->ProgressAt = now;
    }

    if (transmit->Consumer != transmit->Producer &&
        now - transmit->ProgressAt > GENET_TX_STALL_TIMEOUT_MS) {
        ERROR("GENET: no TX progress for %u ms, producer=%u consumer=%u hardware=0x%08x",
            GENET_TX_STALL_TIMEOUT_MS, transmit->Producer, transmit->Consumer, hardwareIndex);
        return OS_ETIMEOUT;
    }
    return OS_EOK;
}

/**
 * Report frames the MAC dropped because the receive ring was full. The card
 * keeps this count in the upper half of its index register, so the loop that
 * walks the descriptors never sees it.
 */
static oserr_t
__ReportReceiveDiscards(
    _In_ EthernetDevice_t* device,
    _In_ uint32_t          hardwareIndex)
{
    GenetController_t*   controller = device->Controller;
    GenetReceiveQueue_t* receive = &controller->Queues.Receive;
    uint32_t             discards;
    oserr_t              status;

    discards = (hardwareIndex >> GENET_RING_DISCARD_SHIFT) & GENET_RING_DISCARD_MASK;
    if (discards <= receive->ReportedDiscards) {
        receive->ReportedDiscards = (uint16_t)discards;
        return OS_EOK;
    }

    for (uint32_t i = receive->ReportedDiscards; i < discards; i++) {
        GenetLogPacket(controller, GENET_EVENT_RX_RING_FULL, 0, 0);
        EthernetReportReceiveDrop(device, EthernetReceiveNoBuffer);
    }
    receive->ReportedDiscards = (uint16_t)discards;

    // Clear the counter well before it can overflow.
    if (discards < GENET_RING_DISCARD_RESET_THRESHOLD) {
        return OS_EOK;
    }
    status = GenetRegisterWrite(
        &controller->Registers,
        GENET_RX_RING + GENET_RING_HARDWARE_INDEX,
        0
    );
    if (status != OS_EOK) {
        ERROR("GENET: clearing the RX ring-full drop counter failed: %u", status);
        return status;
    }
    receive->ReportedDiscards = 0;
    return OS_EOK;
}

/**
 * Check the status word the card wrote in front of a received frame. A good
 * frame fills exactly one buffer (start and end flags both set), carries no
 * error bit, and has a length between an Ethernet header and a full frame.
 * The length the card reports includes the GENET_RX_PREFIX bytes in front.
 */
static bool
__ReceivedFrameIsValid(
    _In_ uint32_t frameStatus,
    _In_ uint32_t length)
{
    if ((frameStatus & GENET_PACKET_FLAGS) != GENET_PACKET_FLAGS) {
        return false;
    }
    if (frameStatus & GENET_RX_ERRORS) {
        return false;
    }
    return length >= GENET_RX_PREFIX + ETHERNET_HEADER_SIZE &&
           length <= GENET_RX_PREFIX + ETHERNET_FRAME_SIZE;
}

/**
 * Read the status word the card wrote at the start of an RX buffer. Its upper
 * half is the length, including the GENET_RX_PREFIX bytes, and its lower half
 * holds the flags.
 * @return true for a good frame. lengthOut then holds the frame length alone.
 */
static bool
__ReadReceivedFrame(
    _In_  GenetController_t* controller,
    _In_  const uint8_t*     buffer,
    _Out_ uint32_t*          lengthOut)
{
    uint32_t frameStatus;
    uint32_t length;

    memcpy(&frameStatus, buffer, sizeof(frameStatus));
    length = frameStatus >> GENET_DESCRIPTOR_LENGTH_SHIFT;
    if (!__ReceivedFrameIsValid(frameStatus, length)) {
        GenetLogPacket(controller, GENET_EVENT_RX_ERROR, length, frameStatus);
        *lengthOut = 0;
        return false;
    }

    *lengthOut = length - GENET_RX_PREFIX;
    GenetLogPacket(controller, GENET_EVENT_RX_RECEIVED, *lengthOut, __FrameEtherType(buffer + GENET_RX_PREFIX));
    return true;
}

/**
 * Handle a frame the card wrote into a client slot. The slot is taken back
 * from the card first, so the CPU sees what the card wrote. A good frame for
 * us completes the slot. Any other frame is dropped, and the slot is given to
 * the card again behind the same descriptor, whose address does not change.
 * Loaded[index] is cleared when the slot no longer sits behind the descriptor.
 */
static void
__ReceiveDirect(
    _In_ EthernetDevice_t* device,
    _In_ uint32_t          index,
    _In_ EthernetSlot_t*   slot)
{
    GenetController_t*        controller = device->Controller;
    GenetReceiveQueue_t*      receive = &controller->Queues.Receive;
    struct EthernetRxChecksum checksum;
    const uint8_t*            buffer;
    uint64_t                  address;
    uint32_t                  length;
    oserr_t                   status;

    // The whole buffer is taken back. Without a bounce buffer this only
    // costs cache work. With one, the bytes after the frame are copied too,
    // which only touches the client's own slot.
    status = EthernetPacketEndDma(slot, GENET_RX_BUFFER_SIZE);
    if (status != OS_EOK) {
        ERROR("GENET: taking RX slot of descriptor %u back from the card failed: %u", index, status);
        EthernetReportReceiveDrop(device, EthernetReceiveError);
        EthernetComplete(device, slot, status, 0);
        receive->Loaded[index] = NULL;
        return;
    }

    buffer = (const uint8_t*)EthernetPacketBytes(slot) - GENET_RX_PREFIX;
    if (__ReadReceivedFrame(controller, buffer, &length)) {
        if (__AddressedToUs(controller, buffer + GENET_RX_PREFIX)) {
            __ReadReceiveChecksum(buffer, &checksum);
            GenetLogPacket(controller, GENET_EVENT_RX_DELIVERED, length,
                __FrameEtherType(buffer + GENET_RX_PREFIX));
            EthernetCompleteReceive(device, slot, length, &checksum);
            receive->Loaded[index] = NULL;
            return;
        }
        GenetLogPacket(controller, GENET_EVENT_RX_REJECTED, length, 0);
        EthernetReportReceiveDrop(device, EthernetReceiveFiltered);
    } else {
        EthernetReportReceiveDrop(device, EthernetReceiveError);
    }

    status = EthernetPacketBeginDma(slot, GENET_RX_PREFIX, GENET_RX_BUFFER_SIZE, &address);
    if (status != OS_EOK) {
        ERROR("GENET: giving RX slot of descriptor %u to the card again failed: %u", index, status);
        EthernetComplete(device, slot, status, 0);
        receive->Loaded[index] = NULL;
    }
}

/**
 * Handle a frame the card wrote into the private buffer of a descriptor.
 */
static void
__ReceivePrivate(
    _In_ EthernetDevice_t* device,
    _In_ uint32_t          index)
{
    GenetController_t* controller = device->Controller;
    const uint8_t*     buffer = controller->Queues.Storage.Data + index * GENET_STORAGE_STRIDE;
    uint32_t           length;

    if (__ReadReceivedFrame(controller, buffer, &length)) {
        __ReceiveCopy(device, buffer, length);
    } else {
        EthernetReportReceiveDrop(device, EthernetReceiveError);
    }
}

static oserr_t
__PollReceive(
    _In_ EthernetDevice_t* device)
{
    GenetController_t*   controller = device->Controller;
    GenetQueues_t*       queues = &controller->Queues;
    GenetReceiveQueue_t* receive = &queues->Receive;
    EthernetSlot_t*      slot;
    uint32_t             hardwareIndex;
    uint16_t             completed;
    uint16_t             count;
    uint32_t             index;
    oserr_t              status;

    hardwareIndex = GenetRegisterRead(
        &controller->Registers,
        GENET_RX_RING + GENET_RING_HARDWARE_INDEX
    );
    status = __ReportReceiveDiscards(device, hardwareIndex);
    if (status != OS_EOK) {
        return status;
    }

    // The card can only be ahead by the size of its ring, no matter how many
    // client slots are waiting.
    completed = (uint16_t)((hardwareIndex & GENET_RING_INDEX_MASK) - receive->HardwareBase);
    count = (uint16_t)(completed - receive->DmaConsumer);
    if (count > GENET_RING_COUNT) {
        ERROR("GENET: the RX ring index %u is %u frames ahead, more than the ring holds", completed, count);
        return OS_EPROTOCOL;
    }
    dma_mb();

    for (unsigned i = 0; i < count; i++) {
        index = receive->DmaConsumer % GENET_RING_COUNT;
        slot = receive->Loaded[index];
        if (slot != NULL) {
            __ReceiveDirect(device, index, slot);
        } else {
            __ReceivePrivate(device, index);
        }
        receive->DmaConsumer++;

        // A descriptor whose slot was completed gets the next waiting slot,
        // or its private buffer. A private buffer is swapped for a slot as
        // soon as one waits.
        if (receive->Loaded[index] == NULL && (slot != NULL || receive->PostedSlots.Count)) {
            status = GenetQueuesLoadReceive(device, index);
            if (status != OS_EOK) {
                return status;
            }
        }
    }
    dma_mb();

    // Hand the handled descriptors back to the card.
    status = GenetRegisterWrite(
        &controller->Registers,
        GENET_RX_RING + GENET_RING_SOFTWARE_INDEX,
        (uint16_t)(receive->DmaConsumer + receive->HardwareBase)
    );
    if (status != OS_EOK) {
        ERROR("GENET: writing the RX consumer index failed: %u", status);
    }
    return status;
}

void
GenetTransferPoll(
    _In_ EthernetDevice_t* device)
{
    GenetController_t* controller = device->Controller;
    oserr_t            status;

    if (controller->Queues.DmaState != GENET_DMA_STATE_MAY_BE_RUNNING) {
        return;
    }

    // Both polls log what went wrong. The session is faulted here, because
    // the rings can no longer be trusted after either failure.
    status = __PollTransmit(device);
    if (status != OS_EOK) {
        EthernetFault(device, status);
        return;
    }

    status = __PollReceive(device);
    if (status != OS_EOK) {
        EthernetFault(device, status);
    }
}
