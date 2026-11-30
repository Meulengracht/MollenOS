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
 * Queue setup, start, pause, resume and stop. See queues.h.
 *
 * Logging: each failure is logged once, where it is detected. A call into
 * another GEM function that logs its own failures is passed on as it is.
 */

#include <os/barrier.h>
#include <ddk/time.h>
#include <ddk/utils.h>
#include <string.h>

#include "rp1-gem.h"

_Static_assert(sizeof(Rp1GemDescriptor_t) == RP1_GEM_DESCRIPTOR_SIZE,
    "descriptors must match the 16-byte layout of DMACFG.ADDR64");
_Static_assert(RP1_GEM_RX_BUFFER_SIZE % RP1_GEM_RX_BUFFER_UNIT == 0 &&
               RP1_GEM_RX_BUFFER_SIZE / RP1_GEM_RX_BUFFER_UNIT <= 0xFFU,
    "the RX buffer size must fit DMACFG.RXBS");
_Static_assert(RP1_GEM_BUFFERS_OFFSET % RP1_GEM_RX_BUFFER_ALIGNMENT == 0 &&
               RP1_GEM_RX_BUFFER_SIZE % RP1_GEM_RX_BUFFER_ALIGNMENT == 0,
    "private RX buffers must stay aligned");

Rp1GemDescriptor_t*
Rp1GemQueuesDescriptor(
    _In_ Rp1GemController_t* controller,
    _In_ uint32_t            ringOffset,
    _In_ uint32_t            index)
{
    return (Rp1GemDescriptor_t*)(controller->Queues.Storage.Data + ringOffset) + index;
}

/**
 * Device address of the first byte of a part of the storage.
 */
static uint64_t
__StorageAddress(
    _In_ Rp1GemController_t* controller,
    _In_ uint32_t            offset)
{
    return controller->Queues.Storage.Address + offset;
}

/**
 * Device address of the private RX buffer of a descriptor.
 */
static uint64_t
__PrivateBuffer(
    _In_ Rp1GemController_t* controller,
    _In_ uint32_t            index)
{
    return __StorageAddress(controller, RP1_GEM_BUFFERS_OFFSET + index * RP1_GEM_RX_BUFFER_SIZE);
}

void
Rp1GemQueuesWriteReceive(
    _In_ Rp1GemController_t* controller,
    _In_ uint32_t            index,
    _In_ uint64_t            address)
{
    Rp1GemDescriptor_t* descriptor = Rp1GemQueuesDescriptor(controller, RP1_GEM_RX_RING_OFFSET, index);
    uint32_t            low = (uint32_t)address & RP1_GEM_RX_ADDRESS_MASK;

    if (index == RP1_GEM_RX_COUNT - 1U) {
        low |= RP1_GEM_RX_WRAP;
    }

    // The low word holds USED, so it goes last. The GEM must see the cleared
    // control word and the high address before it sees the buffer as free.
    descriptor->Control = 0;
    descriptor->AddressHigh = (uint32_t)(address >> 32);
    dma_wmb();
    descriptor->Address = low;
}

void
Rp1GemQueuesLoadReceive(
    _In_ EthernetDevice_t* device,
    _In_ uint32_t          index)
{
    Rp1GemController_t*         controller = device->Controller;
    Rp1GemQueues_t*             queues = &controller->Queues;
    Rp1GemPostedReceiveSlots_t* posted = &queues->Receive.PostedSlots;
    EthernetSlot_t*             slot = NULL;
    uint64_t                    address = __PrivateBuffer(controller, index);
    oserr_t                     status;

    // Take the oldest waiting slot the GEM can be given. Admission checked
    // that each slot has room for a full buffer around its frame. A slot that
    // still fails is given back to the client as failed.
    while (posted->Count) {
        slot = posted->Slots[posted->Head];
        posted->Slots[posted->Head] = NULL;
        posted->Head = (posted->Head + 1) % ETHERNET_SLOTS;
        posted->Count--;

        status = EthernetPacketBeginDma(slot, RP1_GEM_RX_OFFSET, RP1_GEM_RX_BUFFER_SIZE, &address);
        if (status == OS_EOK) {
            break;
        }

        ERROR("RP1 GEM: giving an RX slot to the GEM failed: %u", status);
        EthernetComplete(device, slot, status, 0);
        slot = NULL;
        address = __PrivateBuffer(controller, index);
    }

    queues->Receive.Loaded[index] = slot;
    Rp1GemQueuesWriteReceive(controller, index, address);
}

/**
 * Write DMACFG: the RX buffer size of queue 0, the burst length, all of the
 * packet memory, no byte swapping, no checksum offload, no timestamp words
 * and 64-bit addresses. The same settings as the Linux driver
 * (macb_configure_dma) for RP1.
 */
static oserr_t
__ConfigureDma(
    _In_ Rp1GemController_t* controller)
{
    uint32_t value;
    oserr_t  status;

    value = Rp1GemRegisterRead(&controller->Registers, RP1_GEM_DMACFG);
    value &= ~(RP1_GEM_DMACFG_RXBS_MASK | RP1_GEM_DMACFG_FBLDO_MASK | RP1_GEM_DMACFG_ENDIA_DESC |
               RP1_GEM_DMACFG_ENDIA_PKT | RP1_GEM_DMACFG_TXCOEN | RP1_GEM_DMACFG_RXEXT |
               RP1_GEM_DMACFG_TXEXT);
    value |= (RP1_GEM_RX_BUFFER_SIZE / RP1_GEM_RX_BUFFER_UNIT) << RP1_GEM_DMACFG_RXBS_SHIFT;
    value |= RP1_GEM_DMA_BURST_LENGTH | RP1_GEM_DMACFG_RXBMS_FULL | RP1_GEM_DMACFG_TXPBMS |
             RP1_GEM_DMACFG_ADDR64;

    status = Rp1GemRegisterWrite(&controller->Registers, RP1_GEM_DMACFG, value);
    if (status != OS_EOK) {
        ERROR("RP1 GEM: writing DMACFG 0x%08x failed: %u", value, status);
        return status;
    }

    // The read back also makes sure the posted write has reached the GEM.
    if (Rp1GemRegisterRead(&controller->Registers, RP1_GEM_DMACFG) != value) {
        ERROR("RP1 GEM: DMACFG does not read back as 0x%08x", value);
        return OS_EDEVFAULT;
    }
    return OS_EOK;
}

/**
 * Write one ring base register and check that it reads back.
 */
static oserr_t
__WriteBase(
    _In_ Rp1GemController_t* controller,
    _In_ size_t              offset,
    _In_ uint32_t            value)
{
    oserr_t status;

    status = Rp1GemRegisterWrite(&controller->Registers, offset, value);
    if (status != OS_EOK) {
        ERROR("RP1 GEM: writing ring base register 0x%zx failed: %u", offset, status);
        return status;
    }

    if (Rp1GemRegisterRead(&controller->Registers, offset) != value) {
        ERROR("RP1 GEM: ring base register 0x%zx does not read back as 0x%08x", offset, value);
        return OS_EDEVFAULT;
    }
    return OS_EOK;
}

/**
 * Point queue 0 at its rings and every other queue at the dummy descriptor.
 * The upper address halves are shared by all queues.
 */
static oserr_t
__WriteRingBases(
    _In_ Rp1GemController_t* controller)
{
    uint64_t transmitRing = __StorageAddress(controller, RP1_GEM_TX_RING_OFFSET);
    uint64_t receiveRing = __StorageAddress(controller, RP1_GEM_RX_RING_OFFSET);
    uint64_t dummy = __StorageAddress(controller, RP1_GEM_DUMMY_OFFSET);
    oserr_t  status;

    status = __WriteBase(controller, RP1_GEM_TBQPH, (uint32_t)(transmitRing >> 32));
    if (status != OS_EOK) {
        return status;
    }

    status = __WriteBase(controller, RP1_GEM_RBQPH, (uint32_t)(receiveRing >> 32));
    if (status != OS_EOK) {
        return status;
    }

    status = __WriteBase(controller, RP1_GEM_TBQP, (uint32_t)transmitRing);
    if (status != OS_EOK) {
        return status;
    }

    status = __WriteBase(controller, RP1_GEM_RBQP, (uint32_t)receiveRing);
    if (status != OS_EOK) {
        return status;
    }

    for (uint32_t queue = 1; queue < RP1_GEM_MAX_QUEUES; queue++) {
        if (!(controller->Hardware.QueueMask & (1U << queue))) {
            continue;
        }

        status = __WriteBase(controller, RP1_GEM_QUEUE_TBQP(queue), (uint32_t)dummy);
        if (status != OS_EOK) {
            return status;
        }

        status = __WriteBase(controller, RP1_GEM_QUEUE_RBQP(queue), (uint32_t)dummy);
        if (status != OS_EOK) {
            return status;
        }
    }
    return OS_EOK;
}

/**
 * Lay out the storage: every TX descriptor used and empty, every RX
 * descriptor on its private buffer, and the dummy descriptor used and
 * wrapping in both directions.
 */
static void
__BuildRings(
    _In_ Rp1GemController_t* controller)
{
    Rp1GemDescriptor_t* descriptor;

    memset(controller->Queues.Storage.Data, 0, RP1_GEM_STORAGE_SIZE);

    for (uint32_t i = 0; i < RP1_GEM_TX_COUNT; i++) {
        descriptor = Rp1GemQueuesDescriptor(controller, RP1_GEM_TX_RING_OFFSET, i);
        descriptor->Control = RP1_GEM_TX_USED | (i == RP1_GEM_TX_COUNT - 1U ? RP1_GEM_TX_WRAP : 0);
    }

    for (uint32_t i = 0; i < RP1_GEM_RX_COUNT; i++) {
        Rp1GemQueuesWriteReceive(controller, i, __PrivateBuffer(controller, i));
    }

    // One descriptor serves as a full RX ring and an empty TX ring, as the
    // Linux tie-off does for unused queues.
    descriptor = (Rp1GemDescriptor_t*)(controller->Queues.Storage.Data + RP1_GEM_DUMMY_OFFSET);
    descriptor->Address = RP1_GEM_RX_USED | RP1_GEM_RX_WRAP;
    descriptor->Control = RP1_GEM_TX_USED | RP1_GEM_TX_WRAP;
    dma_wmb();
}

oserr_t
Rp1GemQueuesPrepare(
    _In_ EthernetDevice_t* device)
{
    Rp1GemController_t* controller = device->Controller;
    Rp1GemQueues_t*     queues = &controller->Queues;
    uint64_t            first;
    uint64_t            last;
    oserr_t             status;

    // The GEM must be off before it is set up again, and the ring base
    // registers can only be written while it is off. Both steps log their
    // own failures.
    status = Rp1GemQueuesStop(device);
    if (status != OS_EOK) {
        return status;
    }

    status = Rp1GemMacInitialize(controller);
    if (status != OS_EOK) {
        return status;
    }

    // The storage is kept across restarts and freed when the controller is destroyed.
    if (queues->Storage.Buffer == NULL) {
        status = EthernetDmaAllocate(controller->Dma, RP1_GEM_STORAGE_SIZE, &queues->Storage);
        if (status != OS_EOK) {
            ERROR("RP1 GEM: allocating %u bytes of DMA storage failed: %u", RP1_GEM_STORAGE_SIZE, status);
            return status;
        }
    }

    // TBQPH and RBQPH hold one upper half for every ring, so the rings and the
    // dummy descriptor must share it.
    first = __StorageAddress(controller, 0);
    last = __StorageAddress(controller, RP1_GEM_BUFFERS_OFFSET - 1U);
    if ((first >> 32) != (last >> 32)) {
        ERROR("RP1 GEM: the rings at 0x%llx cross a 4 GiB boundary", (unsigned long long)first);
        return OS_ENOTSUPPORTED;
    }

    __BuildRings(controller);

    status = __ConfigureDma(controller);
    if (status != OS_EOK) {
        return status;
    }

    status = __WriteRingBases(controller);
    if (status != OS_EOK) {
        return status;
    }

    ETHERNET_LOG("RP1 GEM queues prepared: TX=%u RX=%u buffer-bytes=%u DMA=0x%llx",
        RP1_GEM_TX_COUNT, RP1_GEM_RX_COUNT, RP1_GEM_RX_BUFFER_SIZE, (unsigned long long)first);
    return OS_EOK;
}

oserr_t
Rp1GemQueuesStart(
    _In_ EthernetDevice_t* device)
{
    Rp1GemController_t* controller = device->Controller;
    struct PhyLink      link;
    oserr_t             status;

    ETHERNET_LOG("RP1 GEM queues start");

    // The client posted its first receive slots after prepare. The receiver
    // is off, so every descriptor can be given a slot now. Descriptors left
    // over keep their private buffers.
    for (uint32_t i = 0; i < RP1_GEM_RX_COUNT; i++) {
        if (!controller->Queues.Receive.PostedSlots.Count) {
            break;
        }
        Rp1GemQueuesLoadReceive(device, i);
    }
    dma_wmb();

    controller->Queues.Transmit.ProgressAt = DDKGetTimeMs(OSTimeSource_MONOTONIC);
    controller->Queues.State = RP1_GEM_QUEUES_WAITING_FOR_LINK;

    // A read that fails within the limit gives a down link, and the queues
    // wait for the next good read. Applying an up link switches the GEM on.
    // Both calls log their own failures.
    status = Rp1GemLinkReadPhy(controller, &link);
    if (status != OS_EOK) {
        return status;
    }
    return Rp1GemLinkApply(controller, &link);
}

oserr_t
Rp1GemQueuesPause(
    _InOut_ Rp1GemController_t* controller)
{
    oserr_t status;

    // Rp1GemMacStop logs the step that failed.
    status = Rp1GemMacStop(controller);
    if (status != OS_EOK) {
        return status;
    }
    dma_mb();
    controller->Queues.State = RP1_GEM_QUEUES_WAITING_FOR_LINK;
    ETHERNET_LOG("RP1 GEM queues paused: TX waiting=%u",
        controller->Queues.Transmit.Producer - controller->Queues.Transmit.Consumer);
    return OS_EOK;
}

/**
 * Move the frames still waiting in the TX ring to its start, in order. The
 * transmitter is off, and it starts at the first descriptor when it comes on
 * again. Every finished frame must have been completed before this.
 */
static void
__ReorderTransmit(
    _In_ Rp1GemController_t* controller)
{
    Rp1GemTransmitQueue_t* transmit = &controller->Queues.Transmit;
    EthernetSlot_t*        slots[RP1_GEM_TX_COUNT];
    uint32_t               addresses[RP1_GEM_TX_COUNT];
    uint32_t               addressesHigh[RP1_GEM_TX_COUNT];
    uint32_t               lengths[RP1_GEM_TX_COUNT];
    uint32_t               waiting = transmit->Producer - transmit->Consumer;
    Rp1GemDescriptor_t*    descriptor;
    uint32_t               control;

    for (uint32_t i = 0; i < waiting; i++) {
        uint32_t index = (transmit->Consumer + i) % RP1_GEM_TX_COUNT;

        descriptor = Rp1GemQueuesDescriptor(controller, RP1_GEM_TX_RING_OFFSET, index);
        slots[i] = transmit->Slots[index];
        addresses[i] = descriptor->Address;
        addressesHigh[i] = descriptor->AddressHigh;
        lengths[i] = descriptor->Control & RP1_GEM_TX_LENGTH_MASK;
    }

    for (uint32_t i = 0; i < RP1_GEM_TX_COUNT; i++) {
        descriptor = Rp1GemQueuesDescriptor(controller, RP1_GEM_TX_RING_OFFSET, i);
        control = i == RP1_GEM_TX_COUNT - 1U ? RP1_GEM_TX_WRAP : 0;
        if (i < waiting) {
            transmit->Slots[i] = slots[i];
            descriptor->Address = addresses[i];
            descriptor->AddressHigh = addressesHigh[i];
            descriptor->Control = control | lengths[i] | RP1_GEM_TX_LAST;
        } else {
            transmit->Slots[i] = NULL;
            descriptor->Control = control | RP1_GEM_TX_USED;
        }
    }
    dma_wmb();

    transmit->Consumer = 0;
    transmit->Producer = waiting;
}

oserr_t
Rp1GemQueuesResume(
    _In_ EthernetDevice_t* device)
{
    Rp1GemController_t* controller = device->Controller;
    Rp1GemQueues_t*     queues = &controller->Queues;
    uint32_t            completed;
    uint32_t            control;
    oserr_t             status;

    // A frame the GEM finished before the pause still has its descriptor in
    // the ring. Complete those first, so only waiting frames are moved.
    status = Rp1GemTransferCompleteTransmit(device, &completed);
    if (status != OS_EOK) {
        return status;
    }
    __ReorderTransmit(controller);

    status = __WriteBase(controller, RP1_GEM_TBQP,
        (uint32_t)__StorageAddress(controller, RP1_GEM_TX_RING_OFFSET));
    if (status != OS_EOK) {
        return status;
    }

    // Note that DMA may run before the enable write is confirmed. Cleanup
    // must then confirm the GEM stopped.
    queues->State = RP1_GEM_QUEUES_RUNNING;
    queues->Transmit.ProgressAt = DDKGetTimeMs(OSTimeSource_MONOTONIC);
    control = Rp1GemRegisterRead(&controller->Registers, RP1_GEM_NCR) | RP1_GEM_NCR_RE | RP1_GEM_NCR_TE;
    status = Rp1GemRegisterWrite(&controller->Registers, RP1_GEM_NCR, control);
    if (status != OS_EOK) {
        ERROR("RP1 GEM: switching the transmitter and receiver on failed: %u", status);
        return status;
    }

    if ((Rp1GemRegisterRead(&controller->Registers, RP1_GEM_NCR) & (RP1_GEM_NCR_RE | RP1_GEM_NCR_TE)) !=
        (RP1_GEM_NCR_RE | RP1_GEM_NCR_TE)) {
        ERROR("RP1 GEM: the transmitter and receiver do not read back as on");
        return OS_EDEVFAULT;
    }

    // The causes stay disabled while the queues are stopped or wait for the
    // link. With the GEM on again they are switched on, HRESP included.
    // Without an interrupt this does nothing.
    status = Rp1GemInterruptUnmask(controller, RP1_GEM_INTERRUPT_CAUSES);
    if (status != OS_EOK) {
        ERROR("RP1 GEM: enabling the interrupt causes failed: %u", status);
        return status;
    }

    ETHERNET_LOG("RP1 GEM queues running: TX waiting=%u completed=%u",
        queues->Transmit.Producer, completed);
    if (queues->Transmit.Producer == queues->Transmit.Consumer) {
        return OS_EOK;
    }
    return Rp1GemQueuesStartTransmit(controller);
}

oserr_t
Rp1GemQueuesStartTransmit(
    _In_ Rp1GemController_t* controller)
{
    uint32_t control;
    oserr_t  status;

    control = Rp1GemRegisterRead(&controller->Registers, RP1_GEM_NCR);
    status = Rp1GemRegisterWrite(&controller->Registers, RP1_GEM_NCR, control | RP1_GEM_NCR_TSTART);
    if (status != OS_EOK) {
        ERROR("RP1 GEM: starting the transmitter failed: %u", status);
        return status;
    }

    // The value does not matter. The read makes the posted write reach the GEM.
    (void)Rp1GemRegisterRead(&controller->Registers, RP1_GEM_NCR);
    return OS_EOK;
}

oserr_t
Rp1GemQueuesStop(
    _In_ EthernetDevice_t* device)
{
    Rp1GemController_t* controller = device->Controller;
    Rp1GemQueues_t*     queues = &controller->Queues;
    oserr_t             status;

    // A window that never proved to hold a usable GEM was never started.
    if (controller->Hardware.State != RP1_GEM_HARDWARE_IDENTIFIED) {
        return OS_EOK;
    }

    // Rp1GemMacStop logs the step that failed. The state is kept on failure,
    // since the GEM may still use the slots.
    status = Rp1GemMacStop(controller);
    if (status != OS_EOK) {
        return status;
    }
    dma_mb();

    // The GEM no longer uses the storage or any slot, so every slot reference
    // can be dropped. The storage itself is kept.
    ETHERNET_LOG("RP1 GEM queues stopped");
    queues->State = RP1_GEM_QUEUES_STOPPED;
    memset(&queues->Transmit, 0, sizeof(queues->Transmit));
    memset(&queues->Receive, 0, sizeof(queues->Receive));
    return OS_EOK;
}
