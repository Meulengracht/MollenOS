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
 */

#include <os/barrier.h>
#include <ddk/time.h>
#include <ddk/utils.h>
#include <string.h>

#include "rp1-gem.h"

static const uint8_t g_broadcastAddress[RP1_GEM_MAC_ADDRESS_SIZE] = {255, 255, 255, 255, 255, 255};

/**
 * Put a receive slot on the waiting list. The GEM writes the frame
 * RP1_GEM_RX_OFFSET bytes into the RX buffer, so the buffer starts that far
 * in front of the frame and must keep the RX buffer alignment. The CPU
 * address has the same offset within its page as the device address.
 */
static oserr_t
__PostReceive(
    _In_ Rp1GemController_t* controller,
    _In_ EthernetSlot_t*     slot)
{
    Rp1GemPostedReceiveSlots_t* posted = &controller->Queues.Receive.PostedSlots;
    uintptr_t                   buffer = (uintptr_t)EthernetPacketBytes(slot) - RP1_GEM_RX_OFFSET;

    if (!EthernetPacketHasDma(slot) || buffer & (RP1_GEM_RX_BUFFER_ALIGNMENT - 1)) {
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
Rp1GemTransferSubmit(
    _In_ EthernetDevice_t* device,
    _In_ EthernetSlot_t*   slot)
{
    Rp1GemController_t*    controller = device->Controller;
    Rp1GemTransmitQueue_t* transmit = &controller->Queues.Transmit;
    Rp1GemDescriptor_t*    descriptor;
    uint8_t*               frame;
    uint64_t               address;
    uint32_t               control;
    uint32_t               index;
    uint32_t               length;
    uint32_t               packetLength;
    oserr_t                status;

    // A receive slot only waits here until a descriptor is free for it.
    if (EthernetPacketIsReceive(slot)) {
        return __PostReceive(controller, slot);
    }

    if (transmit->Producer - transmit->Consumer == RP1_GEM_TX_CAPACITY) {
        return OS_EBUSY;
    }

    // The GEM reads the frame from the client slot. A frame below the minimum
    // size is padded with zeros within the slot, so no old bytes go out on
    // the wire. The GEM appends the CRC.
    frame = EthernetPacketBytes(slot);
    packetLength = EthernetPacketLength(slot);
    length = packetLength < ETHERNET_MIN_FRAME_SIZE ? ETHERNET_MIN_FRAME_SIZE : packetLength;
    if (!EthernetPacketHasDma(slot) || length > EthernetPacketSpace(slot)) {
        return OS_EINVALPARAMS;
    }
    memset(frame + packetLength, 0, length - packetLength);

    status = EthernetPacketBeginDma(slot, 0, length, &address);
    if (status != OS_EOK) {
        ERROR("RP1 GEM: giving a TX slot to the GEM failed: %u", status);
        return status;
    }

    // The descriptor still has USED set, so the GEM ignores it while the
    // address is written. Writing the control word without USED hands it over.
    index = transmit->Producer % RP1_GEM_TX_COUNT;
    descriptor = Rp1GemQueuesDescriptor(controller, RP1_GEM_TX_RING_OFFSET, index);
    control = length | RP1_GEM_TX_LAST;
    if (index == RP1_GEM_TX_COUNT - 1U) {
        control |= RP1_GEM_TX_WRAP;
    }
    descriptor->AddressHigh = (uint32_t)(address >> 32);
    descriptor->Address = (uint32_t)address;
    dma_wmb();
    descriptor->Control = control;
    dma_wmb();

    // A frame queued on an empty ring starts the stall clock. On a busy ring
    // the clock runs from the last finished frame.
    if (transmit->Producer == transmit->Consumer) {
        transmit->ProgressAt = DDKGetTimeMs(OSTimeSource_MONOTONIC);
    }
    transmit->Slots[index] = slot;
    transmit->Producer++;

    // While the link is down the frame waits in the ring, and resume starts it.
    if (controller->Queues.State != RP1_GEM_QUEUES_RUNNING) {
        return OS_EOK;
    }

    status = Rp1GemQueuesStartTransmit(controller);
    if (status != OS_EOK) {
        // The frame is in the ring and the GEM may send it, so the caller
        // gets OS_EINPROGRESS. Rp1GemQueuesStartTransmit logged the failure.
        return OS_EINPROGRESS;
    }
    return OS_EOK;
}

oserr_t
Rp1GemTransferCompleteTransmit(
    _In_  EthernetDevice_t* device,
    _Out_ uint32_t*         countOut)
{
    Rp1GemController_t*    controller = device->Controller;
    Rp1GemTransmitQueue_t* transmit = &controller->Queues.Transmit;
    Rp1GemDescriptor_t*    descriptor;
    EthernetSlot_t*        slot;
    uint32_t               control;
    uint32_t               index;

    *countOut = 0;
    while (transmit->Consumer != transmit->Producer) {
        index = transmit->Consumer % RP1_GEM_TX_COUNT;
        descriptor = Rp1GemQueuesDescriptor(controller, RP1_GEM_TX_RING_OFFSET, index);

        // The GEM sets USED again once it has sent the frame.
        control = descriptor->Control;
        if (!(control & RP1_GEM_TX_USED)) {
            break;
        }
        dma_rmb();

        slot = transmit->Slots[index];
        transmit->Slots[index] = NULL;
        transmit->Consumer++;
        (*countOut)++;

        if (control & RP1_GEM_TX_ERRORS) {
            ERROR("RP1 GEM: TX descriptor %u finished with errors, control=0x%08x", index, control);
            EthernetComplete(device, slot, OS_EDEVFAULT, 0);
            return OS_EDEVFAULT;
        }
        EthernetComplete(device, slot, OS_EOK, EthernetPacketLength(slot));
    }
    return OS_EOK;
}

// Logs what tells the reasons for a stalled transmitter apart: the transmit
// status, the registers that set the transmitter up, and the descriptor it
// waits at as the driver wrote it.
// - TSR bit 0 set: the GEM read a descriptor with USED set and stopped. The
//   driver cleared USED, so the GEM did not read the driver's descriptor.
//   Its DMA read went to the wrong place: check TBQPH, the address words and
//   the DMA route from RP1 to memory.
// - TSR has TGO (bit 3) set and bit 0 clear: the transmitter runs and sends
//   nothing. It has no transmit clock.
// - TSR is zero: the start request did not reach the transmitter.
static void
__LogStalledTransmitter(
    _In_ Rp1GemController_t* controller)
{
    Rp1GemTransmitQueue_t* transmit = &controller->Queues.Transmit;
    Rp1GemDescriptor_t*    descriptor;
    uint32_t               index = transmit->Consumer % RP1_GEM_TX_COUNT;

    descriptor = Rp1GemQueuesDescriptor(controller, RP1_GEM_TX_RING_OFFSET, index);
    ERROR("RP1 GEM: stalled transmitter: TSR=0x%08x NCR=0x%08x NCFGR=0x%08x DMACFG=0x%08x TBQPH=0x%08x",
        Rp1GemRegisterRead(&controller->Registers, RP1_GEM_TSR),
        Rp1GemRegisterRead(&controller->Registers, RP1_GEM_NCR),
        Rp1GemRegisterRead(&controller->Registers, RP1_GEM_NCFGR),
        Rp1GemRegisterRead(&controller->Registers, RP1_GEM_DMACFG),
        Rp1GemRegisterRead(&controller->Registers, RP1_GEM_TBQPH));
    ERROR("RP1 GEM: stalled transmitter: ring at 0x%llx, descriptor %u has address 0x%08x%08x, control 0x%08x",
        (unsigned long long)(controller->Queues.Storage.Address + RP1_GEM_TX_RING_OFFSET), index,
        descriptor->AddressHigh, descriptor->Address, descriptor->Control);
}

static oserr_t
__PollTransmit(
    _In_ EthernetDevice_t* device)
{
    Rp1GemController_t*    controller = device->Controller;
    Rp1GemTransmitQueue_t* transmit = &controller->Queues.Transmit;
    uint32_t               completed;
    uint32_t               position;
    uint64_t               ring;
    uint64_t               now;
    oserr_t                status;

    status = Rp1GemTransferCompleteTransmit(device, &completed);
    if (status != OS_EOK) {
        return status;
    }

    // Finished frames, and a down link, restart the stall clock. A pulled
    // cable must not fault the session, so the stall check only counts time
    // with the link up.
    now = DDKGetTimeMs(OSTimeSource_MONOTONIC);
    if (completed != 0 || controller->Queues.State != RP1_GEM_QUEUES_RUNNING) {
        transmit->ProgressAt = now;
    }

    if (transmit->Consumer == transmit->Producer) {
        return OS_EOK;
    }

    if (now - transmit->ProgressAt > RP1_GEM_TX_STALL_TIMEOUT_MS) {
        ERROR("RP1 GEM: no TX progress for %u ms, producer=%u consumer=%u TBQP=0x%08x",
            RP1_GEM_TX_STALL_TIMEOUT_MS, transmit->Producer, transmit->Consumer,
            Rp1GemRegisterRead(&controller->Registers, RP1_GEM_TBQP));
        __LogStalledTransmitter(controller);
        return OS_ETIMEOUT;
    }

    if (controller->Queues.State != RP1_GEM_QUEUES_RUNNING) {
        return OS_EOK;
    }

    // The GEM can stop in front of a waiting frame without reporting it, for
    // example when a start request was lost. TBQP holds the descriptor the
    // transmitter is at. If that is not the end of the waiting frames, start
    // it again, as the Linux driver does on every poll (macb_tx_restart).
    ring = controller->Queues.Storage.Address + RP1_GEM_TX_RING_OFFSET;
    position = (Rp1GemRegisterRead(&controller->Registers, RP1_GEM_TBQP) - (uint32_t)ring) /
               RP1_GEM_DESCRIPTOR_SIZE;
    if (position == transmit->Producer % RP1_GEM_TX_COUNT) {
        return OS_EOK;
    }
    return Rp1GemQueuesStartTransmit(controller);
}

/**
 * Check the transmit and receive status registers. A frame corrupted by a
 * bus error, an underrun or too many retries is an error the rings cannot
 * recover from. A frame dropped for lack of a free descriptor, or lost to an
 * overrun, is reported as a missing receive buffer. The register only says
 * that it happened, so each poll reports at most one of each.
 */
static oserr_t
__PollStatus(
    _In_ EthernetDevice_t* device)
{
    Rp1GemController_t* controller = device->Controller;
    uint32_t            transmitStatus;
    uint32_t            receiveStatus;
    oserr_t             status;

    transmitStatus = Rp1GemRegisterRead(&controller->Registers, RP1_GEM_TSR);
    if (transmitStatus & RP1_GEM_TSR_ERRORS) {
        ERROR("RP1 GEM: the transmitter reports errors, TSR=0x%08x", transmitStatus);
        status = Rp1GemRegisterWrite(&controller->Registers, RP1_GEM_TSR, transmitStatus & RP1_GEM_TSR_ERRORS);
        if (status != OS_EOK) {
            ERROR("RP1 GEM: clearing TSR failed: %u", status);
        }
        return OS_EDEVFAULT;
    }

    receiveStatus = Rp1GemRegisterRead(&controller->Registers, RP1_GEM_RSR);
    receiveStatus &= RP1_GEM_RSR_BNA | RP1_GEM_RSR_OVR;
    if (!receiveStatus) {
        return OS_EOK;
    }

    if (receiveStatus & RP1_GEM_RSR_BNA) {
        EthernetReportReceiveDrop(device, EthernetReceiveNoBuffer);
    }
    if (receiveStatus & RP1_GEM_RSR_OVR) {
        EthernetReportReceiveDrop(device, EthernetReceiveNoBuffer);
    }

    status = Rp1GemRegisterWrite(&controller->Registers, RP1_GEM_RSR, receiveStatus);
    if (status != OS_EOK) {
        ERROR("RP1 GEM: clearing RSR failed: %u", status);
    }
    return status;
}

/**
 * Check the destination address in software as well. The hardware filters
 * are the only ones set up, and this guards against a frame slipping through.
 */
static bool
__AddressedToUs(
    _In_ Rp1GemController_t* controller,
    _In_ const uint8_t*      frame)
{
    return !memcmp(frame, controller->Mac, RP1_GEM_MAC_ADDRESS_SIZE) ||
           !memcmp(frame, g_broadcastAddress, RP1_GEM_MAC_ADDRESS_SIZE);
}

/**
 * Check the control word the GEM wrote into a finished RX descriptor. A good
 * frame fills exactly one buffer (start and end of frame both set) and has a
 * length between an Ethernet header and a full frame.
 * @return true for a good frame. lengthOut then holds the frame length.
 */
static bool
__ReceivedFrameIsValid(
    _In_  uint32_t  control,
    _Out_ uint32_t* lengthOut)
{
    uint32_t length = control & RP1_GEM_RX_LENGTH_MASK;

    *lengthOut = 0;
    if ((control & (RP1_GEM_RX_START_OF_FRAME | RP1_GEM_RX_END_OF_FRAME)) !=
        (RP1_GEM_RX_START_OF_FRAME | RP1_GEM_RX_END_OF_FRAME)) {
        return false;
    }
    if (length < ETHERNET_HEADER_SIZE || length > ETHERNET_FRAME_SIZE) {
        return false;
    }
    *lengthOut = length;
    return true;
}

/**
 * Handle a frame the GEM wrote into a client slot. The slot is taken back
 * from the GEM first, so the CPU sees what the GEM wrote. A good frame for us
 * completes the slot. Any other frame is dropped, and the slot is given to
 * the GEM again behind the same descriptor. Loaded[index] is cleared when the
 * slot no longer sits behind the descriptor.
 * @return true if the slot was given again. addressOut then holds its address.
 */
static bool
__ReceiveDirect(
    _In_  EthernetDevice_t* device,
    _In_  uint32_t          index,
    _In_  EthernetSlot_t*   slot,
    _In_  uint32_t          control,
    _Out_ uint64_t*         addressOut)
{
    Rp1GemController_t*   controller = device->Controller;
    Rp1GemReceiveQueue_t* receive = &controller->Queues.Receive;
    const uint8_t*        frame;
    uint32_t              length;
    oserr_t               status;

    // The whole buffer is taken back. Without a bounce buffer this only
    // costs cache work. With one, the bytes after the frame are copied too,
    // which only touches the client's own slot.
    status = EthernetPacketEndDma(slot, RP1_GEM_RX_BUFFER_SIZE);
    if (status != OS_EOK) {
        ERROR("RP1 GEM: taking the RX slot of descriptor %u back from the GEM failed: %u", index, status);
        EthernetReportReceiveDrop(device, EthernetReceiveError);
        EthernetComplete(device, slot, status, 0);
        receive->Loaded[index] = NULL;
        return false;
    }

    frame = EthernetPacketBytes(slot);
    if (__ReceivedFrameIsValid(control, &length)) {
        if (__AddressedToUs(controller, frame)) {
            EthernetComplete(device, slot, OS_EOK, length);
            receive->Loaded[index] = NULL;
            return false;
        }
        EthernetReportReceiveDrop(device, EthernetReceiveFiltered);
    } else {
        EthernetReportReceiveDrop(device, EthernetReceiveError);
    }

    status = EthernetPacketBeginDma(slot, RP1_GEM_RX_OFFSET, RP1_GEM_RX_BUFFER_SIZE, addressOut);
    if (status != OS_EOK) {
        ERROR("RP1 GEM: giving the RX slot of descriptor %u to the GEM again failed: %u", index, status);
        EthernetComplete(device, slot, status, 0);
        receive->Loaded[index] = NULL;
        return false;
    }
    return true;
}

/**
 * Handle a frame the GEM wrote into the private buffer of a descriptor. A
 * good frame for us is copied into the oldest waiting client slot. It is
 * dropped and counted if it is not for us, or if no slot is waiting.
 */
static void
__ReceivePrivate(
    _In_ EthernetDevice_t* device,
    _In_ uint32_t          index,
    _In_ uint32_t          control)
{
    Rp1GemController_t*         controller = device->Controller;
    Rp1GemPostedReceiveSlots_t* posted = &controller->Queues.Receive.PostedSlots;
    const uint8_t*              frame;
    EthernetSlot_t*             slot;
    uint32_t                    length;

    frame = controller->Queues.Storage.Data + RP1_GEM_BUFFERS_OFFSET +
            index * RP1_GEM_RX_BUFFER_SIZE + RP1_GEM_RX_OFFSET;
    if (!__ReceivedFrameIsValid(control, &length)) {
        EthernetReportReceiveDrop(device, EthernetReceiveError);
        return;
    }

    if (!__AddressedToUs(controller, frame)) {
        EthernetReportReceiveDrop(device, EthernetReceiveFiltered);
        return;
    }

    if (!posted->Count) {
        EthernetReportReceiveDrop(device, EthernetReceiveNoBuffer);
        return;
    }

    slot = posted->Slots[posted->Head];
    posted->Slots[posted->Head] = NULL;
    posted->Head = (posted->Head + 1) % ETHERNET_SLOTS;
    posted->Count--;
    memcpy(EthernetPacketBytes(slot), frame, length);
    EthernetComplete(device, slot, OS_EOK, length);
}

static void
__PollReceive(
    _In_ EthernetDevice_t* device)
{
    Rp1GemController_t*   controller = device->Controller;
    Rp1GemReceiveQueue_t* receive = &controller->Queues.Receive;
    Rp1GemDescriptor_t*   descriptor;
    EthernetSlot_t*       slot;
    uint64_t              address;
    uint32_t              control;
    uint32_t              index;

    // The GEM fills the descriptors in ring order, so the first one it has
    // not finished ends the pass. One pass handles at most one ring.
    for (uint32_t i = 0; i < RP1_GEM_RX_COUNT; i++) {
        index = receive->Consumer % RP1_GEM_RX_COUNT;
        descriptor = Rp1GemQueuesDescriptor(controller, RP1_GEM_RX_RING_OFFSET, index);
        if (!(descriptor->Address & RP1_GEM_RX_USED)) {
            break;
        }

        // The control word is written before USED, so read it after.
        dma_rmb();
        control = descriptor->Control;
        slot = receive->Loaded[index];
        receive->Consumer++;

        // A descriptor whose slot was given again keeps it. Any other
        // descriptor gets the next waiting slot, or its private buffer.
        if (slot != NULL && __ReceiveDirect(device, index, slot, control, &address)) {
            Rp1GemQueuesWriteReceive(controller, index, address);
            continue;
        }

        if (slot == NULL) {
            __ReceivePrivate(device, index, control);
        }
        Rp1GemQueuesLoadReceive(device, index);
    }
    dma_wmb();
}

void
Rp1GemTransferPoll(
    _In_ EthernetDevice_t* device)
{
    Rp1GemController_t* controller = device->Controller;
    oserr_t             status;

    if (controller->Queues.State == RP1_GEM_QUEUES_STOPPED) {
        return;
    }

    // The steps log what went wrong. The session is faulted here, because the
    // rings can no longer be trusted after any of these failures.
    status = __PollStatus(device);
    if (status != OS_EOK) {
        EthernetFault(device, status);
        return;
    }

    status = __PollTransmit(device);
    if (status != OS_EOK) {
        EthernetFault(device, status);
        return;
    }

    __PollReceive(device);
}
