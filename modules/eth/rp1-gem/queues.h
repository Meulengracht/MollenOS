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
 * Frame queues: setup, start, pause, resume and stop. The GEM moves frames
 * through rings, which are lists of descriptors in memory, and a descriptor
 * points at one frame buffer. This driver uses queue 0 in each direction and
 * points every other queue at one dummy descriptor. This file holds the queue
 * state and the control path. Moving frames through the running queues is in
 * transfer.h.
 *
 * The GEM only runs its transmitter and receiver while the link is up, as in
 * the Linux driver. Switching the transmitter off moves the GEM's TX position
 * back to the start of the ring, so resume moves the frames still waiting to
 * the start of the ring first.
 */

#ifndef __RP1_GEM_QUEUES_H__
#define __RP1_GEM_QUEUES_H__

#include "../common/mac.h"
#include "../common/netadapter.h"
#include "registers.h"

DECL_STRUCT(Rp1GemController);

// Descriptors in each ring. The Linux driver uses at least 64.
#define RP1_GEM_TX_COUNT 64U
#define RP1_GEM_RX_COUNT 64U

// Frames waiting in the TX ring at most. One descriptor always stays with its
// USED bit set, so the transmitter has a place to stop.
#define RP1_GEM_TX_CAPACITY (RP1_GEM_TX_COUNT - 1U)

// Bytes into an RX buffer where the GEM starts writing a frame (NCFGR.RBOF).
// Two bytes put the IP header after the 14-byte Ethernet header on a 4-byte
// boundary, as NET_IP_ALIGN does in Linux.
#define RP1_GEM_RX_OFFSET 2U

// Size of every RX buffer: the offset, a full frame and its 4-byte CRC, as in
// Linux (mtu + ETH_HLEN + ETH_FCS_LEN + NET_IP_ALIGN), rounded up to the
// RXBS unit. That is 1536 bytes. DRFCS keeps the CRC out of the buffer, but
// the GEM may still write up to the buffer size.
#define RP1_GEM_RX_BUFFER_SIZE \
    ((RP1_GEM_RX_OFFSET + ETHERNET_FRAME_SIZE + ETHERNET_FCS_SIZE + RP1_GEM_RX_BUFFER_UNIT - 1U) / \
     RP1_GEM_RX_BUFFER_UNIT * RP1_GEM_RX_BUFFER_UNIT)

// Room a client RX slot needs after a full-size frame, so the whole RX buffer
// lies inside the slot.
#define RP1_GEM_RX_TAILROOM (RP1_GEM_RX_BUFFER_SIZE - RP1_GEM_RX_OFFSET - ETHERNET_FRAME_SIZE)

// The start of an RX buffer must be a multiple of this. The GEM needs 4 bytes,
// since the low address bits of an RX descriptor hold its flags. 64 bytes is
// the CPU cache line, so no other data shares a line with a buffer.
#define RP1_GEM_RX_BUFFER_ALIGNMENT 64U

// Highest device address the GEM DMA can reach. Linux uses a 44-bit mask for
// a GEM with 64-bit addressing. RP1 sees host memory from 0x10_0000_0000.
#define RP1_GEM_DMA_ADDRESS_LIMIT ((1ULL << 44) - 1ULL)

// Layout of the driver's DMA storage: the TX ring, the RX ring, the dummy
// descriptor for unused queues, and one private RX buffer per descriptor.
// One allocation keeps both rings in the same 4 GiB, which TBQPH and RBQPH
// require.
#define RP1_GEM_TX_RING_OFFSET  0U
#define RP1_GEM_RX_RING_OFFSET  (RP1_GEM_TX_RING_OFFSET + RP1_GEM_TX_COUNT * RP1_GEM_DESCRIPTOR_SIZE)
#define RP1_GEM_DUMMY_OFFSET    (RP1_GEM_RX_RING_OFFSET + RP1_GEM_RX_COUNT * RP1_GEM_DESCRIPTOR_SIZE)
#define RP1_GEM_BUFFERS_OFFSET  (RP1_GEM_DUMMY_OFFSET + RP1_GEM_RX_BUFFER_ALIGNMENT)
#define RP1_GEM_STORAGE_SIZE    (RP1_GEM_BUFFERS_OFFSET + RP1_GEM_RX_COUNT * RP1_GEM_RX_BUFFER_SIZE)

/**
 * @brief One 16-byte descriptor, as the GEM reads it with DMACFG.ADDR64 set.
 * The storage is uncached on ARM64, so every access goes to memory. The
 * fields are volatile, so the compiler does not keep a copy of a word the
 * GEM can change. See registers.h for the bits.
 */
typedef struct Rp1GemDescriptor {
    volatile uint32_t Address;
    volatile uint32_t Control;
    volatile uint32_t AddressHigh;
    volatile uint32_t Reserved;
} Rp1GemDescriptor_t;

/**
 * @brief Client slots, indexed by position in the TX ring.
 * Producer counts the frames handed to the GEM since the ring was last set
 * up or reordered, and Consumer counts the frames the GEM has finished. Both
 * wrap around after 2^32, which is a multiple of the ring size, so a counter
 * modulo RP1_GEM_TX_COUNT is always the descriptor position.
 * ProgressAt is the time of the last sign of progress: a finished frame, a
 * frame queued on an empty ring, or a poll while the link was down. The stall
 * check measures from it.
 */
typedef struct Rp1GemTransmitQueue {
    EthernetSlot_t* Slots[RP1_GEM_TX_COUNT];
    uint64_t        ProgressAt;
    uint32_t        Producer;
    uint32_t        Consumer;
} Rp1GemTransmitQueue_t;

/**
 * @brief First-in, first-out list of client slots waiting for received
 * frames that are not behind a descriptor yet. Head is the oldest waiting
 * slot and Count is how many are waiting. The list holds a full pool of slots.
 */
typedef struct Rp1GemPostedReceiveSlots {
    EthernetSlot_t* Slots[ETHERNET_SLOTS];
    uint32_t        Head;
    uint32_t        Count;
} Rp1GemPostedReceiveSlots_t;

/**
 * @brief Waiting client slots plus our progress through the RX ring.
 * Each descriptor points either at a client slot, which the GEM writes
 * directly, or at its private buffer when no client slot was waiting. Loaded
 * holds the client slot behind each descriptor, or NULL for a private buffer.
 * Consumer counts the descriptors we have handled since the ring was set up.
 * Modulo RP1_GEM_RX_COUNT it is the next descriptor the GEM fills.
 */
typedef struct Rp1GemReceiveQueue {
    Rp1GemPostedReceiveSlots_t PostedSlots;
    EthernetSlot_t*            Loaded[RP1_GEM_RX_COUNT];
    uint32_t                   Consumer;
} Rp1GemReceiveQueue_t;

/**
 * Lifetime of the queues.
 * RP1_GEM_QUEUES_STOPPED: the transmitter and receiver are confirmed off and
 * no client slot is behind a descriptor. Prepare and stop leave this state.
 * RP1_GEM_QUEUES_WAITING_FOR_LINK: the queues are started, but the link is
 * down, so the transmitter and receiver are confirmed off. Client slots may
 * be behind descriptors and frames may wait in the TX ring.
 * RP1_GEM_QUEUES_RUNNING: the transmitter and receiver may be on. Set before
 * the enable write, because the GEM may start even if the write reports a
 * failure.
 */
enum Rp1GemQueueState {
    RP1_GEM_QUEUES_STOPPED,
    RP1_GEM_QUEUES_WAITING_FOR_LINK,
    RP1_GEM_QUEUES_RUNNING
};

/**
 * @brief Frame queues of one controller.
 * The GEM reads frames to send straight from the client slots and writes
 * received frames straight into them (see EthernetPacketBeginDma). Storage
 * holds both rings, the dummy descriptor and one private RX buffer per
 * descriptor, laid out as RP1_GEM_*_OFFSET describes. The driver points an RX
 * descriptor at its private buffer only while no client slot waits, and
 * copies a frame that lands there into the next slot the client posts, or
 * drops it.
 */
typedef struct Rp1GemQueues {
    struct EthernetDma     Storage;
    Rp1GemTransmitQueue_t  Transmit;
    Rp1GemReceiveQueue_t   Receive;
    enum Rp1GemQueueState  State;
} Rp1GemQueues_t;

/**
 * @brief Stop the GEM, set it up again and build both rings. Allocates the
 * DMA storage on first use, points every RX descriptor at its private buffer,
 * marks every TX descriptor as used, ties the other queues to the dummy
 * descriptor and programs DMACFG and the ring base registers. This is the
 * Prepare operation of the common adapter code.
 * @param device Adapter protected by the adapter lock.
 * @return OS_EOK, or the first stop, setup, allocation or register error.
 */
__EXTERN oserr_t
Rp1GemQueuesPrepare(
    _In_ EthernetDevice_t* device);

/**
 * @brief Start the prepared queues. Points RX descriptors at the client slots
 * posted so far, reads the link and, if it is up, switches the transmitter
 * and receiver on. This is the Start operation of the common adapter code.
 * @param device Adapter protected by the adapter lock.
 * @return OS_EOK, or the first PHY read, link or register error. The GEM may
 *         be running even if this fails.
 */
__EXTERN oserr_t
Rp1GemQueuesStart(
    _In_ EthernetDevice_t* device);

/**
 * @brief Stop the queues: halt the transmitter, switch the receiver and the
 * transmitter off and forget every client slot. Also safe on whatever the
 * bootloader left, and when the GEM was never identified. This is the Stop
 * operation of the common adapter code.
 * @param device Adapter protected by the adapter lock.
 * @return OS_EOK once the GEM is confirmed stopped, or nothing ran. Otherwise
 *         the error of the step that failed, and the queue state is kept.
 */
__EXTERN oserr_t
Rp1GemQueuesStop(
    _In_ EthernetDevice_t* device);

/**
 * @brief Switch the transmitter and receiver off after the link went down.
 * Frames waiting in the TX ring stay there, and so do the client slots
 * behind RX descriptors.
 * @param controller Controller with RP1_GEM_QUEUES_RUNNING, protected by the adapter lock.
 * @return OS_EOK and RP1_GEM_QUEUES_WAITING_FOR_LINK, or the stop error with
 *         the state unchanged.
 */
__EXTERN oserr_t
Rp1GemQueuesPause(
    _InOut_ Rp1GemController_t* controller);

/**
 * @brief Switch the transmitter and receiver on once the link is up. Finished
 * TX frames are completed first. The frames still waiting are moved to the
 * start of the TX ring, since the GEM starts there. The interrupt causes are
 * enabled, and the transmitter is started if any frame waits.
 * @param device Adapter with RP1_GEM_QUEUES_WAITING_FOR_LINK, protected by the adapter lock.
 * @return OS_EOK and RP1_GEM_QUEUES_RUNNING, OS_EDEVFAULT for a finished TX
 *         frame with an error or an NCR that does not read back, or a
 *         register error. The GEM may be running even if this fails.
 */
__EXTERN oserr_t
Rp1GemQueuesResume(
    _In_ EthernetDevice_t* device);

/**
 * @brief Point an RX descriptor at the next posted client slot, or at its
 * private buffer when no slot waits, and give it to the GEM. The descriptor
 * must not belong to the GEM. A slot the GEM cannot be given is completed
 * with an error, and the next one is tried.
 * @param device Adapter protected by the adapter lock.
 * @param index Descriptor position in the ring, below RP1_GEM_RX_COUNT.
 */
__EXTERN void
Rp1GemQueuesLoadReceive(
    _In_ EthernetDevice_t* device,
    _In_ uint32_t          index);

/**
 * @brief Give an RX descriptor to the GEM with a buffer address. The control
 * word is cleared and the high address written first. The low address word
 * goes last, since it also clears USED.
 * @param controller State protected by the adapter lock.
 * @param index Descriptor position in the ring, below RP1_GEM_RX_COUNT.
 * @param address Device address of the RX buffer, a multiple of 4.
 */
__EXTERN void
Rp1GemQueuesWriteReceive(
    _In_ Rp1GemController_t* controller,
    _In_ uint32_t            index,
    _In_ uint64_t            address);

/**
 * @brief Get a TX or RX descriptor in the storage.
 * @param controller State with allocated storage, protected by the adapter lock.
 * @param ringOffset RP1_GEM_TX_RING_OFFSET or RP1_GEM_RX_RING_OFFSET.
 * @param index Descriptor position in the ring.
 * @return The descriptor.
 */
__EXTERN Rp1GemDescriptor_t*
Rp1GemQueuesDescriptor(
    _In_ Rp1GemController_t* controller,
    _In_ uint32_t            ringOffset,
    _In_ uint32_t            index);

/**
 * @brief Ask the transmitter to start on the TX ring, then read NCR back. The
 * GEM sits behind PCIe, where a posted write can stay in the fabric. The
 * read makes sure the start request has reached the GEM, as the Linux driver
 * does for RP1.
 * @param controller State with mapped registers, protected by the adapter lock.
 * @return OS_EOK, or the register write error.
 */
__EXTERN oserr_t
Rp1GemQueuesStartTransmit(
    _In_ Rp1GemController_t* controller);

#endif //!__RP1_GEM_QUEUES_H__
