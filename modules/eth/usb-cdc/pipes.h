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
 * One bulk endpoint of an adapter as a pipe of the USB host controller
 * driver (see usb/usb.h, "pipes"). A pipe is bound to one packet pool of the
 * client. A transfer is named by the index of its packet slot, and the frame
 * stays in the client's memory.
 *
 * A packet slot the driver has accepted is in one of four places, see
 * UsbCdcSlotState. Requests are gathered in a batch and leave in one message.
 * Results come back in events on the event loop job, which only marks them
 * (UsbCdcPipeStoreResults). UsbCdcPipeTakeResults hands them to the adapter.
 *
 * Unless a function says otherwise, the caller holds the adapter lock.
 */

#ifndef __USB_CDC_PIPES_H__
#define __USB_CDC_PIPES_H__

#include <ctt_usbhost_service.h>
#include <usb/usb.h>

#include <ddk/eth/netadapter.h>
#include "descriptors.h"

// Most slots of one pipe that are with the controller driver at a time. The
// rest waits in the driver (receive) or is refused as a full queue
// (transmit). The limit of the controller driver itself applies as well, see
// UsbPipe_t.SlotLimit. At full speed four receive transfers are enough for a
// link of 12 Mbit/s. Linux keeps 4 at full speed and 60 at high speed
// (usbnet_update_max_qlen).
#define USBCDC_IN_FLIGHT_MAX            32U
#define USBCDC_IN_FLIGHT_FULL_SPEED_MAX 4U

// Warnings a pipe logs once. Later cases are only counted, as each of them
// could come with every frame.
#define USBCDC_PIPE_REPORT_RESET   0x1U
#define USBCDC_PIPE_REPORT_DROPPED 0x2U
#define USBCDC_PIPE_REPORT_SEND    0x4U

/**
 * @brief Whether the controller driver has a pipe for the endpoint.
 */
enum UsbCdcPipeState {
    // No pipe. The controller driver has no mapping of the pool.
    USBCDC_PIPE_CLOSED,
    // The pipe is open and takes requests.
    USBCDC_PIPE_OPEN,
    // The request to open the pipe got no answer. The controller driver may
    // have mapped the pool, and without the ID of the pipe it cannot be
    // closed. The pool must be treated as in use until the device is removed.
    USBCDC_PIPE_UNKNOWN
};

/**
 * @brief Where an accepted packet slot is.
 */
enum UsbCdcSlotState {
    // Not with this driver, or on its way between two of the states below.
    USBCDC_SLOT_IDLE,
    // Waits in the driver until the pipe has room.
    USBCDC_SLOT_WAITING,
    // In the batch of requests that has not been sent yet.
    USBCDC_SLOT_BATCHED,
    // Sent to the controller driver. Its result has not been handled yet.
    USBCDC_SLOT_SENT
};

/**
 * @brief What can go wrong on a pipe between two good transfers.
 */
enum UsbCdcPipeHealth {
    USBCDC_PIPE_HEALTHY,
    // A transfer failed on the bus. The endpoint is reset before it is used
    // again (UsbCdcPipeRecover).
    USBCDC_PIPE_FAILED
};

struct UsbCdcSlot {
    // The packet of the client while the slot is not idle.
    EthernetSlot_t*            Packet;
    enum UsbCdcSlotState       State;
    // Written by the event loop job under the events lock. Read by the
    // adapter once the slot came out of UsbCdcPipeTakeResults.
    struct ctt_usb_pipe_result Result;
};

typedef struct UsbCdcPipe {
    enum UsbCdcPipeState        State;
    enum UsbCdcPipeHealth       Health;
    // The endpoint of the pipe. Set once when the adapter is created.
    struct UsbCdcEndpoint       Endpoint;
    // Slots that are batched or sent, and the most that may be.
    uint32_t                    InFlight;
    uint32_t                    InFlightLimit;
    // Results in a row that were not a good transfer.
    uint32_t                    FailureStreak;
    // USBCDC_PIPE_REPORT bits of the warnings that were logged once.
    uint32_t                    Reports;
    struct UsbCdcSlot           Slots[ETHERNET_SLOTS];

    // Slot indices that wait for room, oldest first.
    uint16_t                    Waiting[ETHERNET_SLOTS];
    uint32_t                    WaitingHead;
    uint32_t                    WaitingCount;

    // Requests that leave with the next message.
    struct ctt_usb_pipe_request Batch[USB_PIPE_REQUESTS_MAX];
    uint32_t                    BatchCount;

    // The fields below are shared with the event loop job and protected by
    // the events lock.

    // The open pipe, and the round its results must carry. A flush raises
    // the round, so a result that was sent before the flush is told apart
    // from the result of a slot that was submitted again after it.
    UsbPipe_t                   Pipe;
    uint32_t                    Round;
    // Number of slots in the pool the pipe was opened on.
    uint32_t                    SlotCount;
    // One bit per slot index: the slot was sent and its result is expected.
    uint32_t                    Expected[ETHERNET_SLOTS / 32];
    // Slot indices whose result arrived, in the order of arrival.
    uint16_t                    Results[ETHERNET_SLOTS];
    uint32_t                    ResultsHead;
    uint32_t                    ResultsCount;
    // Results that named no expected slot or an old round.
    uint32_t                    DroppedResults;
} UsbCdcPipe_t;

/**
 * @brief Opens the pipe on a packet pool of the client.
 * @param pipe A closed pipe with its endpoint set.
 * @param deviceContext The USB device of the adapter.
 * @param memory Where the pool lies, from EthernetPoolMemory.
 * @param inFlightMax Most slots this driver gives the controller at a time.
 * @return OS_EOK, OS_ENOTSUPPORTED when the controller driver has no pipes,
 *         OS_ENOENT when it no longer has the device, or another error.
 *         After OS_ETIMEOUT the pipe is in USBCDC_PIPE_UNKNOWN. After any
 *         other error it is closed.
 */
__EXTERN oserr_t
UsbCdcPipeOpen(
    _In_ UsbCdcPipe_t*                    pipe,
    _In_ usb_device_context_t*            deviceContext,
    _In_ const struct EthernetPoolMemory* memory,
    _In_ uint32_t                         inFlightMax);

/**
 * @brief Takes every slot back from the controller and closes the pipe.
 *
 * OS_EOK means that the controller driver has no mapping of the pool left
 * and no slot is in a transfer. All slots of the pipe are idle then, and the
 * caller gives them back to the client. After an error nothing may be
 * assumed about the pool, and the call can be made again.
 *
 * @return OS_EOK, also for a pipe that is closed already. OS_ETIMEOUT for a
 *         pipe in USBCDC_PIPE_UNKNOWN. Otherwise the error of the flush or
 *         of the close.
 */
__EXTERN oserr_t
UsbCdcPipeClose(
    _In_ UsbCdcPipe_t* pipe);

/**
 * @brief Closes the pipe on the side of this driver alone. Every slot is idle
 * afterwards. No request is made, so this says nothing about what the
 * controller driver has mapped. Only for a device that was pulled.
 */
__EXTERN void
UsbCdcPipeForget(
    _In_ UsbCdcPipe_t* pipe);

/**
 * @brief Takes every slot back from the controller and keeps the pipe open.
 * Slots that were batched or sent wait in the driver afterwards, in no
 * particular order, also those whose result had arrived but was not taken.
 * @return OS_EOK, or the error of the flush. Nothing changed then.
 */
__EXTERN oserr_t
UsbCdcPipeFlush(
    _In_ UsbCdcPipe_t* pipe);

/**
 * @brief Whether one more slot may be batched.
 */
__EXTERN bool
UsbCdcPipeHasRoom(
    _In_ const UsbCdcPipe_t* pipe);

/**
 * @brief Puts an idle slot at the end of the slots that wait for room.
 * @param slotIndex Index of the slot in its pool, below ETHERNET_SLOTS.
 * @param packet The accepted packet of the client.
 */
__EXTERN void
UsbCdcPipeWait(
    _In_ UsbCdcPipe_t*   pipe,
    _In_ uint32_t        slotIndex,
    _In_ EthernetSlot_t* packet);

/**
 * @brief Takes the slot that waited longest. It is idle afterwards.
 * @return Its packet, or NULL when no slot waits.
 */
__EXTERN EthernetSlot_t*
UsbCdcPipeNextWaiting(
    _In_ UsbCdcPipe_t* pipe);

/**
 * @brief Adds the request of an idle slot to the batch. The batch has room
 * for every slot that may be in flight.
 * @param packet The accepted packet of the client.
 * @param request Slot index, offset and length of the transfer.
 * @return OS_EOK, OS_EBUSY when the pipe has no room, is not open or has
 *         failed, or OS_EINVALPARAMS for a slot index outside the pool or a
 *         slot that is not idle.
 */
__EXTERN oserr_t
UsbCdcPipeBatch(
    _In_ UsbCdcPipe_t*                      pipe,
    _In_ EthernetSlot_t*                    packet,
    _In_ const struct ctt_usb_pipe_request* request);

/**
 * @brief Sends the batch in one message. Does nothing for an empty batch.
 * When the message cannot be sent, every slot of the batch gets a result
 * with the error, as if the controller driver had refused it.
 */
__EXTERN void
UsbCdcPipeSend(
    _In_ UsbCdcPipe_t* pipe);

/**
 * @brief Takes the slot indices whose results have arrived, oldest first.
 * Each of them must then be handed to UsbCdcPipeFinish.
 * @param slotIndices Receives up to capacity indices.
 * @return Number of indices written.
 */
__EXTERN uint32_t
UsbCdcPipeTakeResults(
    _In_  UsbCdcPipe_t* pipe,
    _Out_ uint16_t*     slotIndices,
    _In_  uint32_t      capacity);

/**
 * @brief Ends the transfer of a slot that came out of UsbCdcPipeTakeResults.
 * The slot is idle afterwards and no longer counts as in flight.
 * @param resultOut Receives the result of the transfer.
 * @return The packet of the slot.
 */
__EXTERN EthernetSlot_t*
UsbCdcPipeFinish(
    _In_  UsbCdcPipe_t*               pipe,
    _In_  uint32_t                    slotIndex,
    _Out_ struct ctt_usb_pipe_result* resultOut);

/**
 * @brief Stores the results of one pipe_results event. Called on the event
 * loop job with the events lock held. Makes no request and takes no other
 * lock. A result of another round, or for a slot that is not expected, is
 * counted and dropped.
 * @return true when at least one result was stored.
 */
__EXTERN bool
UsbCdcPipeStoreResults(
    _In_ UsbCdcPipe_t*                     pipe,
    _In_ uint32_t                          round,
    _In_ const struct ctt_usb_pipe_result* results,
    _In_ uint32_t                          count);

#endif //!__USB_CDC_PIPES_H__
