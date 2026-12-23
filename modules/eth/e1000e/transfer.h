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
 * Frame transfer through the queues: accepting packets from the client,
 * finishing sent frames and handing over received frames. The card reads and
 * writes the client slots directly. The queue state and its setup are in
 * queues.h.
 */

#ifndef __E1000E_TRANSFER_H__
#define __E1000E_TRANSFER_H__

#include "../common/netadapter.h"

// Shortest frame that the card can pad to the minimum size by itself (Linux
// names the same limit in e1000_xmit_frame).
#define E1000E_TX_CARD_PADDING_MIN 17U

// A transmit that makes no progress for this long, while the link is up,
// faults the session. Same as the RP1 GEM and GENET drivers.
#define E1000E_TX_STALL_TIMEOUT_MS 5000U

/**
 * @brief Take an accepted packet slot. A transmit slot gets zero padding after
 * a short frame, unless the card fills in a checksum. The card pads such a frame
 * itself. The slot is written into the ring of its direction. The card gets it
 * when E1000eTransferBatchEnd moves the tail register. Receive slots posted
 * before the start are handed over by E1000eQueuesStart. This is the Submit
 * operation of the common adapter code.
 * @param device Adapter protected by the adapter lock.
 * @param slot Accepted slot, with room already set aside for its completion.
 * @return OS_EOK, OS_EBUSY if the ring is full, OS_EINVALPARAMS for a slot the
 *         card cannot use (not mapped, or too little room), OS_ENOTSUPPORTED if
 *         the checksum field lies too far into the frame, or a DMA error. After
 *         an error the slot is unused.
 */
__EXTERN oserr_t
E1000eTransferSubmit(
    _In_ EthernetDevice_t* device,
    _In_ EthernetSlot_t*   slot);

/**
 * @brief Hand the slots submitted since the last call to the card, with one tail
 * write for each ring that got any. Writes nothing if no slot was taken. A
 * failed write faults the session, and the slots stay in the ring until the
 * queues are stopped. This is the BatchEnd operation of the common adapter code.
 * @param device Adapter protected by the adapter lock.
 */
__EXTERN void
E1000eTransferBatchEnd(
    _In_ EthernetDevice_t* device);

/**
 * @brief Finish sent frames and hand over received frames. A frame that is
 * damaged or not for us is dropped, and its slot is given to the card again.
 * One call handles at most one ring of frames in each direction. A stalled
 * transmit or a register error faults the session. This is the Poll operation
 * of the common adapter code.
 * @param device Adapter protected by the adapter lock.
 */
__EXTERN void
E1000eTransferPoll(
    _In_ EthernetDevice_t* device);

#endif //!__E1000E_TRANSFER_H__
