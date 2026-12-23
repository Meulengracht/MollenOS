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
 * Frame queues: setup, start and stop. The card moves frames through rings,
 * which are lists of descriptors in memory, and a descriptor points at one
 * frame buffer. There is one ring for each direction. The driver writes a
 * descriptor and then moves the ring's tail register behind it, which hands
 * the descriptor to the card. One move can hand over several descriptors. The
 * card sets a bit in the descriptor when it is done with it. This file holds the
 * queue state and the control path. Moving frames through the running queues is
 * in transfer.h.
 */

#ifndef __E1000E_QUEUES_H__
#define __E1000E_QUEUES_H__

#include "../common/mac.h"
#include "../common/netadapter.h"
#include "registers.h"

DECL_STRUCT(E1000eController);

// Descriptors in each ring. The card wants a multiple of 8. The TX ring is
// larger, as a frame with a checksum request takes two descriptors.
#define E1000E_TX_COUNT 512U
#define E1000E_RX_COUNT 256U

// Descriptors in use at most. One always stays unused, as a ring whose tail
// has reached its head counts as empty.
#define E1000E_TX_CAPACITY (E1000E_TX_COUNT - 1U)
#define E1000E_RX_CAPACITY (E1000E_RX_COUNT - 1U)

// Room a client RX slot needs after a full-size frame. The card has no field
// for the size of a single buffer, and accepts frames of up to 1522 bytes. The
// room keeps such a frame inside the slot.
#define E1000E_RX_TAILROOM 8U

// Bytes of an RX slot that are given to the card.
#define E1000E_RX_BUFFER_SIZE (ETHERNET_FRAME_SIZE + E1000E_RX_TAILROOM)

// Layout of the driver's DMA storage: the TX ring, then the RX ring.
#define E1000E_TX_RING_SIZE   (E1000E_TX_COUNT * sizeof(E1000eTransmitDescriptor_t))
#define E1000E_RX_RING_SIZE   (E1000E_RX_COUNT * sizeof(E1000eReceiveDescriptor_t))
#define E1000E_TX_RING_OFFSET 0U
#define E1000E_RX_RING_OFFSET (E1000E_TX_RING_OFFSET + E1000E_TX_RING_SIZE)
#define E1000E_STORAGE_SIZE   (E1000E_RX_RING_OFFSET + E1000E_RX_RING_SIZE)

/**
 * Whether the tail register of a ring has followed the slots of the current
 * batch.
 */
enum E1000eTailState {
    // No submitted slot waits for a tail write.
    E1000E_TAIL_CURRENT,
    // Submit wrote descriptors that the card has not been given yet. The end of
    // the batch moves the tail.
    E1000E_TAIL_BEHIND
};

/**
 * @brief Client slots with a frame to send, indexed by position in the TX ring.
 * A context descriptor has no slot, so its entry is NULL. The descriptor of its
 * frame is the next one.
 * Producer counts the descriptors written since the ring was set up, and
 * Consumer counts those of the frames the card has finished. Both wrap around
 * after 2^32, which is a multiple of the ring size, so a counter modulo
 * E1000E_TX_COUNT is always the descriptor position.
 * ProgressAt is the time of the last sign of progress: a finished frame, a
 * frame queued on an empty ring, or a poll while the link was down. The stall
 * check measures from it. Tail says whether the end of the batch has to move the
 * tail register.
 */
typedef struct E1000eTransmitQueue {
    EthernetSlot_t*      Slots[E1000E_TX_COUNT];
    uint64_t             ProgressAt;
    uint32_t             Producer;
    uint32_t             Consumer;
    enum E1000eTailState Tail;
} E1000eTransmitQueue_t;

/**
 * What the next finished RX descriptor holds.
 */
enum E1000eReceiveState {
    // The start of a frame.
    E1000E_RECEIVE_FRAME_START,
    // Another part of a frame that did not fit one buffer. All its parts are
    // dropped.
    E1000E_RECEIVE_FRAME_REST
};

/**
 * @brief Client slots waiting for received frames, indexed by position in the
 * RX ring. Producer counts the slots written into the ring since it was set up,
 * and Consumer counts the descriptors the card has filled and we have handled.
 * They wrap around like the ones of the TX ring. State says what the next
 * descriptor holds. Tail is for slots submitted while the queues run. The start
 * and the poll move the tail for the slots they hand over.
 */
typedef struct E1000eReceiveQueue {
    EthernetSlot_t*         Slots[E1000E_RX_COUNT];
    uint32_t                Producer;
    uint32_t                Consumer;
    enum E1000eReceiveState State;
    enum E1000eTailState    Tail;
} E1000eReceiveQueue_t;

/**
 * Lifetime of the queues.
 */
enum E1000eQueueState {
    // The card was reset or never started. No client slot is behind a
    // descriptor.
    E1000E_QUEUES_STOPPED,
    // The MAC is set up and the rings are empty. The receiver and the
    // transmitter are off. Receive slots may be posted.
    E1000E_QUEUES_PREPARED,
    // The receiver and the transmitter may be on. Set before the first enable
    // write, because the card may start even if the write reports a failure.
    E1000E_QUEUES_RUNNING
};

/**
 * @brief Frame queues of one controller.
 * The card reads frames to send straight from the client slots and writes
 * received frames straight into them (see EthernetPacketBeginDma). Storage
 * holds both rings, laid out as E1000E_*_RING_OFFSET describes. It is
 * allocated by the first prepare and kept until the controller is destroyed.
 */
typedef struct E1000eQueues {
    struct EthernetDma    Storage;
    E1000eTransmitQueue_t Transmit;
    E1000eReceiveQueue_t  Receive;
    enum E1000eQueueState State;
} E1000eQueues_t;

/**
 * @brief Reset the card, set up its MAC again and build two empty rings. The
 * ring storage is allocated on first use. This is the Prepare operation of the
 * common adapter code.
 * @param device Adapter protected by the adapter lock.
 * @return OS_EOK and E1000E_QUEUES_PREPARED, or the first reset, setup,
 *         allocation or register error.
 */
__EXTERN oserr_t
E1000eQueuesPrepare(
    _In_ EthernetDevice_t* device);

/**
 * @brief Turn the prepared queues on, hand the receive slots posted so far to
 * the card, and switch its interrupt causes on. Logs which checksum features the
 * client enabled. This is the Start operation of the common adapter code.
 * @param device Adapter protected by the adapter lock.
 * @return OS_EOK, or the first register error. The card may be running even if
 *         this fails.
 */
__EXTERN oserr_t
E1000eQueuesStart(
    _In_ EthernetDevice_t* device);

/**
 * @brief Reset the card and forget every client slot. Nothing is done to a card
 * that never answered. On a controller in E1000E_STATE_READY the MAC is set up
 * again after the reset, so its link can still be followed. This is the Stop
 * operation of the common adapter code.
 * @param device Adapter protected by the adapter lock.
 * @return OS_EOK and E1000E_QUEUES_STOPPED once the card is confirmed reset, or
 *         nothing ever ran. Otherwise the error of the reset, and the queue
 *         state and all slots are kept.
 */
__EXTERN oserr_t
E1000eQueuesStop(
    _In_ EthernetDevice_t* device);

/**
 * @brief Hand every written RX descriptor to the card by moving the tail
 * register.
 * @param controller State protected by the adapter lock, with the receiver on.
 * @return Register access status.
 */
__EXTERN oserr_t
E1000eQueuesMoveReceiveTail(
    _In_ E1000eController_t* controller);

/**
 * @brief Get a TX descriptor in the storage.
 * @param controller State with allocated storage, protected by the adapter lock.
 * @param index Descriptor position, below E1000E_TX_COUNT.
 * @return The descriptor.
 */
__EXTERN E1000eTransmitDescriptor_t*
E1000eQueuesTransmitDescriptor(
    _In_ E1000eController_t* controller,
    _In_ uint32_t            index);

/**
 * @brief Get an RX descriptor in the storage.
 * @param controller State with allocated storage, protected by the adapter lock.
 * @param index Descriptor position, below E1000E_RX_COUNT.
 * @return The descriptor.
 */
__EXTERN E1000eReceiveDescriptor_t*
E1000eQueuesReceiveDescriptor(
    _In_ E1000eController_t* controller,
    _In_ uint32_t            index);

#endif //!__E1000E_QUEUES_H__
