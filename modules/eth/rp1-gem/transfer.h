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
 * finishing sent frames and handing over received frames. The GEM reads and
 * writes the client slots directly. The queue state and its setup are in
 * queues.h.
 */

#ifndef __RP1_GEM_TRANSFER_H__
#define __RP1_GEM_TRANSFER_H__

#include "../common/netadapter.h"

// A transmit that makes no progress for this long, while the link is up,
// faults the session. Same as GENET.
#define RP1_GEM_TX_STALL_TIMEOUT_MS 5000U

/**
 * @brief Take an accepted packet slot. A receive slot is put on the list of
 * slots waiting for a descriptor. A transmit slot gets zero padding after a
 * short frame and is handed to the GEM. The transmitter is started when the
 * link is up, otherwise the frame waits in the ring until it comes up. This
 * is the Submit operation of the common adapter code.
 * @param device Adapter protected by the adapter lock.
 * @param slot Accepted slot, with room already set aside for its completion.
 * @return OS_EOK, OS_EBUSY if the ring or the waiting list is full,
 *         OS_EINVALPARAMS for a slot the GEM cannot use (not mapped, an RX
 *         buffer off its alignment, or no room for padding),
 *         OS_EINPROGRESS if the frame is in the ring but the start request
 *         failed, or a DMA error that left the slot unused.
 */
__EXTERN oserr_t
Rp1GemTransferSubmit(
    _In_ EthernetDevice_t* device,
    _In_ EthernetSlot_t*   slot);

/**
 * @brief Complete the TX frames the GEM has finished, oldest first.
 * @param device Adapter protected by the adapter lock.
 * @param countOut Receives the number of frames completed.
 * @return OS_EOK, or OS_EDEVFAULT for a frame the GEM finished with an error.
 *         That frame is completed with the error, and later ones are left.
 */
__EXTERN oserr_t
Rp1GemTransferCompleteTransmit(
    _In_  EthernetDevice_t* device,
    _Out_ uint32_t*         countOut);

/**
 * @brief Finish sent frames and hand over received frames. A frame the GEM
 * wrote into a client slot completes that slot. A frame in a private buffer
 * is copied into the next waiting slot. Each handled RX descriptor gets the
 * next waiting slot. One call handles at most one ring of frames in each
 * direction. While the link is up, a transmitter that stopped in front of a
 * waiting frame is started again. A transmit or bus error, a stalled transmit
 * or a register error faults the session. This is the Poll operation of the
 * common adapter code.
 * @param device Adapter protected by the adapter lock.
 */
__EXTERN void
Rp1GemTransferPoll(
    _In_ EthernetDevice_t* device);

#endif //!__RP1_GEM_TRANSFER_H__
