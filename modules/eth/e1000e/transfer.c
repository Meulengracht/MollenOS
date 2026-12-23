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
 * Frame transfer through the queues. See transfer.h.
 *
 * A batch of packets from the client costs one register access. This is the tail
 * write in E1000eTransferBatchEnd, which hands all its slots to the card.
 * Everything else is read from the descriptors in memory.
 */

#include <ddk/time.h>
#include <ddk/utils.h>
#include <os/barrier.h>
#include <string.h>

#include "e1000e.h"

static const uint8_t g_broadcastAddress[E1000E_MAC_ADDRESS_SIZE] = { 255, 255, 255, 255, 255, 255 };

/**
 * Write a receive slot into the next free RX descriptor. The card does not see
 * it before the tail register is moved.
 */
static oserr_t
__PostReceive(
    _In_ E1000eController_t* controller,
    _In_ EthernetSlot_t*     slot)
{
    E1000eReceiveQueue_t*      receive = &controller->Queues.Receive;
    uint32_t                   index = receive->Producer % E1000E_RX_COUNT;
    E1000eReceiveDescriptor_t* descriptor;
    uint64_t                   address;
    oserr_t                    status;

    if (receive->Producer - receive->Consumer == E1000E_RX_CAPACITY) {
        return OS_EBUSY;
    }

    status = EthernetPacketBeginDma(slot, 0, E1000E_RX_BUFFER_SIZE, &address);
    if (status != OS_EOK) {
        ERROR("e1000e %u: giving an RX slot to the card failed: %u", controller->Device->Base.Id, status);
        return status;
    }

    // Status still says finished if the descriptor was used before.
    descriptor = E1000eQueuesReceiveDescriptor(controller, index);
    descriptor->Address = address;
    descriptor->Status = 0;
    receive->Slots[index] = slot;
    receive->Producer++;
    return OS_EOK;
}

static oserr_t
__SubmitReceive(
    _In_ E1000eController_t* controller,
    _In_ EthernetSlot_t*     slot)
{
    oserr_t status;

    if (!EthernetPacketHasDma(slot) || EthernetPacketSpace(slot) < E1000E_RX_BUFFER_SIZE) {
        return OS_EINVALPARAMS;
    }

    status = __PostReceive(controller, slot);
    if (status != OS_EOK) {
        return status;
    }

    // Before the start the receiver is off, and the start moves the tail. On
    // running queues the end of the batch moves it.
    if (controller->Queues.State == E1000E_QUEUES_RUNNING) {
        controller->Queues.Receive.Tail = E1000E_TAIL_BEHIND;
    }
    return OS_EOK;
}

/**
 * Write a context descriptor at the end of the TX ring. It tells the card where
 * the checksum of the next frame starts and where the result goes. The card
 * would also use it for later frames, but every frame gets its own, as in Linux
 * (e1000_tx_csum). The driver then need not track what the card remembers.
 */
static void
__PostChecksumContext(
    _In_ E1000eController_t*              controller,
    _In_ const struct EthernetTxChecksum* checksum)
{
    E1000eTransmitQueue_t*      transmit = &controller->Queues.Transmit;
    E1000eTransmitDescriptor_t* descriptor;

    // The card does not report a context descriptor, so RS stays clear.
    descriptor = E1000eQueuesTransmitDescriptor(controller, transmit->Producer % E1000E_TX_COUNT);
    descriptor->Address = (uint64_t)checksum->Start << E1000E_CONTEXT_START_SHIFT |
        ((uint64_t)checksum->Start + checksum->Offset) << E1000E_CONTEXT_FIELD_SHIFT;
    descriptor->Command = E1000E_TX_DEXT | (checksum->Udp ? 0 : E1000E_CONTEXT_TCP);
    descriptor->Status = 0;
    transmit->Producer++;
}

static oserr_t
__SubmitTransmit(
    _In_ E1000eController_t* controller,
    _In_ EthernetSlot_t*     slot)
{
    E1000eTransmitQueue_t*      transmit = &controller->Queues.Transmit;
    uint32_t                    packetLength = EthernetPacketLength(slot);
    uint32_t                    length = packetLength;
    uint32_t                    minimum = ETHERNET_MIN_FRAME_SIZE;
    uint32_t                    needed = 1;
    struct EthernetTxChecksum   checksum;
    bool                        fillChecksum;
    E1000eTransmitDescriptor_t* descriptor;
    uint8_t*                    frame;
    uint32_t                    index;
    uint64_t                    address;
    oserr_t                     status;

    // A frame with a checksum request takes a context descriptor as well. The
    // card pads such a frame itself (TCTL.PSP), as in Linux. QEMU's model of the
    // card counts padding from the driver as part of the TCP or UDP length,
    // which makes the checksum wrong.
    fillChecksum = EthernetPacketTxChecksum(slot, &checksum);
    if (fillChecksum) {
        if ((uint32_t)checksum.Start + checksum.Offset > E1000E_CONTEXT_FIELD_MAX) {
            return OS_ENOTSUPPORTED;
        }
        minimum = E1000E_TX_CARD_PADDING_MIN;
        needed = 2;
    }

    if (E1000E_TX_CAPACITY - (transmit->Producer - transmit->Consumer) < needed) {
        return OS_EBUSY;
    }

    // The card reads the frame from the client slot. A frame below the minimum
    // size is padded with zeros within the slot, so no old bytes go out on the
    // wire. The card appends the CRC.
    if (length < minimum) {
        length = minimum;
    }
    if (!EthernetPacketHasDma(slot) || length > EthernetPacketSpace(slot)) {
        return OS_EINVALPARAMS;
    }
    frame = EthernetPacketBytes(slot);
    memset(frame + packetLength, 0, length - packetLength);

    status = EthernetPacketBeginDma(slot, 0, length, &address);
    if (status != OS_EOK) {
        ERROR("e1000e %u: giving a TX slot to the card failed: %u", controller->Device->Base.Id, status);
        return status;
    }

    // A frame queued on an empty ring starts the stall clock. On a busy ring
    // the clock runs from the last finished frame.
    if (transmit->Producer == transmit->Consumer) {
        transmit->ProgressAt = DDKGetTimeMs(OSTimeSource_MONOTONIC);
    }

    // The card reads the descriptors only once the tail has moved behind them,
    // at the end of the batch.
    if (fillChecksum) {
        __PostChecksumContext(controller, &checksum);
    }
    index = transmit->Producer % E1000E_TX_COUNT;
    descriptor = E1000eQueuesTransmitDescriptor(controller, index);
    descriptor->Address = address;
    descriptor->Command = length | E1000E_TX_EOP | E1000E_TX_IFCS | E1000E_TX_RS;
    descriptor->Status = 0;
    if (fillChecksum) {
        descriptor->Command |= E1000E_TX_DEXT | E1000E_TX_DATA;
        descriptor->Status = E1000E_TX_TXSM;
    }
    transmit->Slots[index] = slot;
    transmit->Producer++;
    transmit->Tail = E1000E_TAIL_BEHIND;
    return OS_EOK;
}

oserr_t
E1000eTransferSubmit(
    _In_ EthernetDevice_t* device,
    _In_ EthernetSlot_t*   slot)
{
    if (EthernetPacketIsReceive(slot)) {
        return __SubmitReceive(device->Controller, slot);
    }
    return __SubmitTransmit(device->Controller, slot);
}

void
E1000eTransferBatchEnd(
    _In_ EthernetDevice_t* device)
{
    E1000eController_t*    controller = device->Controller;
    E1000eTransmitQueue_t* transmit = &controller->Queues.Transmit;
    E1000eReceiveQueue_t*  receive = &controller->Queues.Receive;
    oserr_t                status;

    // The slots of the batch were accepted and are in the ring. A failed tail
    // write may still have reached the card, so they stay there and the session
    // faults. The stop gives them back once the card is reset. The write is not
    // repeated by a later batch, and logs its own failure.
    if (transmit->Tail == E1000E_TAIL_BEHIND) {
        transmit->Tail = E1000E_TAIL_CURRENT;

        // The register write has a memory barrier in front of it, so the card
        // finds the descriptors complete.
        status = E1000eMacWrite(controller, E1000E_TDT, transmit->Producer % E1000E_TX_COUNT);
        if (status != OS_EOK) {
            EthernetFault(device, status);
        }
    }

    if (receive->Tail == E1000E_TAIL_BEHIND) {
        receive->Tail = E1000E_TAIL_CURRENT;
        status = E1000eQueuesMoveReceiveTail(controller);
        if (status != OS_EOK) {
            EthernetFault(device, status);
        }
    }
}

/**
 * Complete the frames the card has sent, oldest first.
 * @return Number of frames completed.
 */
static uint32_t
__CompleteTransmit(
    _In_ EthernetDevice_t* device)
{
    E1000eController_t*    controller = device->Controller;
    E1000eTransmitQueue_t* transmit = &controller->Queues.Transmit;
    EthernetSlot_t*        slot;
    uint32_t               completed = 0;
    uint32_t               last;
    uint32_t               index;

    while (transmit->Consumer != transmit->Producer) {
        // The card reports only the descriptor of the frame. A context
        // descriptor in front of it is free again together with the frame.
        last = transmit->Consumer;
        if (transmit->Slots[last % E1000E_TX_COUNT] == NULL) {
            last++;
        }
        index = last % E1000E_TX_COUNT;
        if (!(E1000eQueuesTransmitDescriptor(controller, index)->Status & E1000E_TX_DD)) {
            break;
        }

        slot = transmit->Slots[index];
        transmit->Slots[index] = NULL;
        transmit->Consumer = last + 1;
        completed++;
        EthernetComplete(device, slot, OS_EOK, EthernetPacketLength(slot));
    }
    return completed;
}

static oserr_t
__PollTransmit(
    _In_ EthernetDevice_t* device)
{
    E1000eController_t*    controller = device->Controller;
    E1000eTransmitQueue_t* transmit = &controller->Queues.Transmit;
    uint32_t               completed;
    uint64_t               now;

    // Finished frames, and a down link, restart the stall clock. The card stops
    // sending while the link is down and keeps the frames in the ring. A pulled
    // cable must not fault the session.
    completed = __CompleteTransmit(device);
    now = DDKGetTimeMs(OSTimeSource_MONOTONIC);
    if (completed != 0 || !E1000eLinkIsUp(controller)) {
        transmit->ProgressAt = now;
    }

    if (transmit->Consumer == transmit->Producer || now - transmit->ProgressAt <= E1000E_TX_STALL_TIMEOUT_MS) {
        return OS_EOK;
    }

    ERROR("e1000e %u: no TX progress for %u ms, producer=%u consumer=%u TDH=%u TDT=%u TCTL=0x%08x STATUS=0x%08x",
        controller->Device->Base.Id, E1000E_TX_STALL_TIMEOUT_MS, transmit->Producer, transmit->Consumer,
        E1000eRegisterRead(&controller->Registers, E1000E_TDH),
        E1000eRegisterRead(&controller->Registers, E1000E_TDT),
        E1000eRegisterRead(&controller->Registers, E1000E_TCTL),
        E1000eRegisterRead(&controller->Registers, E1000E_STATUS));
    return OS_ETIMEOUT;
}

/**
 * Move past one filled descriptor in the state of the RX ring. A frame that
 * fills several buffers is dropped whole. Its last part has EOP set and could
 * otherwise pass for a frame of its own. Linux does the same
 * (FLAG2_IS_DISCARDING).
 * @return true if the descriptor holds a whole frame.
 */
static bool
__TakeFramePart(
    _InOut_ E1000eReceiveQueue_t* receive,
    _In_    uint8_t               descriptorStatus)
{
    enum E1000eReceiveState previous = receive->State;

    if (!(descriptorStatus & E1000E_RX_EOP)) {
        receive->State = E1000E_RECEIVE_FRAME_REST;
        return false;
    }
    receive->State = E1000E_RECEIVE_FRAME_START;
    return previous == E1000E_RECEIVE_FRAME_START;
}

/**
 * Check the destination address in software as well. The filters of the card
 * are set up for the same addresses, and this guards against a frame slipping
 * through.
 */
static bool
__AddressedToUs(
    _In_ E1000eController_t* controller,
    _In_ const uint8_t*      frame)
{
    return !memcmp(frame, controller->Mac, E1000E_MAC_ADDRESS_SIZE) ||
           !memcmp(frame, g_broadcastAddress, E1000E_MAC_ADDRESS_SIZE);
}

/**
 * Read what the card found out about the checksums of a received frame. A frame
 * with a wrong checksum gets no result, like one that was not checked. The
 * client then checks it by itself. Linux does the same (e1000_rx_checksum).
 */
static void
__ReadReceiveChecksum(
    _In_  const E1000eReceiveDescriptor_t* descriptor,
    _Out_ struct EthernetRxChecksum*       checksum)
{
    uint8_t descriptorStatus = descriptor->Status;

    checksum->Flags = 0;
    checksum->Sum = 0;
    if ((descriptorStatus & E1000E_RX_IXSM) || (descriptor->Errors & E1000E_RX_CHECKSUM_ERRORS)) {
        return;
    }
    if (descriptorStatus & (E1000E_RX_TCPCS | E1000E_RX_UDPCS)) {
        checksum->Flags = CTT_NETADAPTER_COMPLETION_FLAG_RX_CHECKSUM_VERIFIED;
    }
}

/**
 * Handle one filled RX descriptor. A good frame completes its slot. For any
 * other frame the slot is written into the ring again, at the tail.
 */
static void
__ReceiveFrame(
    _In_ EthernetDevice_t*                device,
    _In_ const E1000eReceiveDescriptor_t* descriptor,
    _In_ EthernetSlot_t*                  slot)
{
    E1000eController_t*       controller = device->Controller;
    uint32_t                  length = descriptor->Length;
    uint32_t                  written = length < E1000E_RX_BUFFER_SIZE ? length : E1000E_RX_BUFFER_SIZE;
    struct EthernetRxChecksum checksum;
    bool                      valid;
    oserr_t                   status;

    // A valid frame is whole and undamaged, and its length lies between an
    // Ethernet header and a full frame.
    valid = __TakeFramePart(&controller->Queues.Receive, descriptor->Status) &&
        !(descriptor->Errors & E1000E_RX_FRAME_ERRORS) &&
        length >= ETHERNET_HEADER_SIZE && length <= ETHERNET_FRAME_SIZE;

    // The slot is taken back before the frame is read, so the CPU sees what the
    // card wrote.
    status = EthernetPacketEndDma(slot, written);
    if (status != OS_EOK) {
        ERROR("e1000e %u: taking an RX slot back from the card failed: %u", controller->Device->Base.Id, status);
        EthernetReportReceiveDrop(device, EthernetReceiveError);
        EthernetComplete(device, slot, status, 0);
        return;
    }

    if (valid && __AddressedToUs(controller, EthernetPacketBytes(slot))) {
        __ReadReceiveChecksum(descriptor, &checksum);
        EthernetCompleteReceive(device, slot, length, &checksum);
        return;
    }
    EthernetReportReceiveDrop(device, valid ? EthernetReceiveFiltered : EthernetReceiveError);

    // __PostReceive logs its own failure.
    status = __PostReceive(controller, slot);
    if (status != OS_EOK) {
        EthernetComplete(device, slot, status, 0);
    }
}

static oserr_t
__PollReceive(
    _In_ EthernetDevice_t* device)
{
    E1000eController_t*        controller = device->Controller;
    E1000eReceiveQueue_t*      receive = &controller->Queues.Receive;
    uint32_t                   posted = receive->Producer;
    E1000eReceiveDescriptor_t* descriptor;
    EthernetSlot_t*            slot;
    uint32_t                   index;

    // The card fills the descriptors in ring order, so the first one it has not
    // finished ends the pass. Slots posted again during the pass wait for the
    // next one, which bounds the pass.
    while (receive->Consumer != posted) {
        index = receive->Consumer % E1000E_RX_COUNT;
        descriptor = E1000eQueuesReceiveDescriptor(controller, index);
        if (!(descriptor->Status & E1000E_RX_DD)) {
            break;
        }

        // DD is written last, so the other fields are read after it.
        dma_rmb();
        slot = receive->Slots[index];
        receive->Slots[index] = NULL;
        receive->Consumer++;
        __ReceiveFrame(device, descriptor, slot);
    }

    // One tail write hands over every slot that was posted again.
    if (receive->Producer == posted) {
        return OS_EOK;
    }
    return E1000eQueuesMoveReceiveTail(controller);
}

void
E1000eTransferPoll(
    _In_ EthernetDevice_t* device)
{
    E1000eController_t* controller = device->Controller;
    oserr_t             status;

    if (controller->Queues.State != E1000E_QUEUES_RUNNING) {
        return;
    }

    // The steps log what went wrong. Only a new start, which resets the card,
    // gets the rings going again after a failure.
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
