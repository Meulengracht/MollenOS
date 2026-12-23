/**
 * Copyright 2026, Philip Meulengracht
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
 * USB pipes
 *
 * A pipe is one bulk endpoint bound to one memory pool of a client. The pool
 * is cut into slots of one size. Opening the pipe attaches the pool and maps
 * every slot for the controller once. After that a transfer is named by its
 * slot index, and nothing is attached, mapped or allocated for a transfer:
 * a submit makes one call to start the device access of the slot, a
 * completion one call to end it.
 *
 * Each slot is one transfer record of the manager (UsbManagerTransfer_t) that
 * is kept for as long as the pipe is open. It goes through HCITransferQueue
 * like every other bulk transfer. The manager hands its end to this file
 * instead of answering a request and destroying the record. The controller
 * driver takes the descriptors of a transfer from its fixed pool while the
 * transfer is queued and puts them back when it ends, so an idle slot holds
 * none of them.
 *
 * The rules of a pipe (docs/usb-ethernet-design.md, P1 to P7):
 * - A slot is in at most one transfer.
 * - Every request ends in exactly one result, unless a flush takes the slot
 *   back first.
 * - A flush answers when no slot is with the controller and the device access
 *   of every slot has ended. It raises the round number of the pipe, and
 *   every results event carries the round it belongs to.
 * - A close answers OS_EOK only when every mapping is gone and the pool is
 *   released. OS_ENOENT from a flush or a close means that this driver has no
 *   mapping of the pool. While it may have one, they answer OS_EBUSY or wait.
 * - When the device is pulled, every slot comes back with OS_ENOENT. The
 *   detach then unmaps the pool itself. A small record of the pipe stays until
 *   the client flushes or closes it, so later requests get OS_ENOENT as well.
 * - Only the client that opened a pipe may use it.
 */

#ifndef __USB_PIPE_H__
#define __USB_PIPE_H__

#include <ds/list.h>
#include <gracht/server.h>
#include <os/osdefs.h>
#include <os/types/shm.h>
#include <usb/usb.h>

typedef struct UsbManagerController UsbManagerController_t;
typedef struct UsbManagerTransfer   UsbManagerTransfer_t;

// Most slots one pipe may have. A pool of the shared Ethernet code has 128.
#define USB_PIPE_SLOTS_MAX 1024

// Most requests in one submit_pipe message and most results in one
// pipe_results event. Both fit a message of 2048 bytes with room to spare.
#define USB_PIPE_BATCH_MAX 32

enum UsbPipeState {
    // Requests are accepted.
    USB_PIPE_OPEN,
    // A flush waits for the slots that are with the controller. New requests
    // are refused.
    USB_PIPE_FLUSHING,
    // The device was pulled. Every request is answered with OS_ENOENT.
    USB_PIPE_GONE,
    // The device was pulled and a flush waits for the slots.
    USB_PIPE_GONE_FLUSHING,
    // Every mapping is gone and the pool is released. The device was pulled,
    // was not there when the pipe was opened, or its controller stopped.
    // Requests are answered with OS_ENOENT. The next flush or close is
    // answered with OS_ENOENT too and frees the record.
    USB_PIPE_DETACHED
};

enum UsbPipeSlotState {
    // The client has the slot.
    USB_PIPE_SLOT_IDLE,
    // The slot is in a transfer: with the controller, or waiting for it.
    USB_PIPE_SLOT_QUEUED,
    // The transfer ended and its result waits to be sent to the client.
    USB_PIPE_SLOT_DONE
};

/**
 * @brief One slot of a pipe: its transfer record and the result of its last
 * transfer while that waits to be sent.
 */
typedef struct UsbManagerPipeSlot {
    UsbManagerTransfer_t* Transfer;
    enum UsbPipeSlotState State;
    oserr_t               Status;
    enum USBTransferCode  Result;
    uint32_t              Length;
} UsbManagerPipeSlot_t;

/**
 * @brief An open pipe of a controller.
 */
typedef struct UsbManagerPipe {
    element_t         Header;
    uint32_t          ID;
    uuid_t            DeviceID;     // The controller device the pipe is on.
    gracht_conn_t     Client;       // The client that opened the pipe.
    enum UsbPipeState State;
    uint32_t          Round;        // Raised by every flush that succeeds.

    USBAddress_t              Address;
    enum USBTransferDirection Direction;

    OSHandle_t     Pool;            // This driver's view of the client's pool.
    uint32_t       PoolOffset;      // First byte of slot 0 inside the view.
    uint32_t       SlotSize;
    uint32_t       SlotCount;
    UsbManagerPipeSlot_t* Slots;
    uint32_t       QueuedCount;     // Slots in USB_PIPE_SLOT_QUEUED.

    // Slots in USB_PIPE_SLOT_DONE, in the order their transfers ended. A ring
    // of SlotCount entries: DoneHead is the oldest entry.
    uint16_t* DoneQueue;
    uint32_t  DoneHead;
    uint32_t  DoneCount;

    // The number of results in the event that is being sent, 0 when none is.
    // The pipe must not be freed and its results must not be dropped until the
    // send has returned, also if it lets another job of the driver run.
    uint32_t  SendingCount;

    // The flush request that waits for its answer, NULL when none does. It
    // waits for the queued slots and for a results event that is being sent.
    struct gracht_message* FlushMessage;

    // The close request that waits for a results event that is being sent,
    // NULL when none does.
    struct gracht_message* CloseMessage;

    // USB_PIPE_REPORT_* bits of the lines this pipe has printed. A client
    // that breaks a rule may do so for every frame, and each line must come
    // once.
    uint8_t Reports;
} UsbManagerPipe_t;

// The pipe printed that a request named a slot that is in a transfer.
#define USB_PIPE_REPORT_SLOT_QUEUED   (1 << 0)
// The pipe printed that a request named a slot the pipe does not have.
#define USB_PIPE_REPORT_SLOT_UNKNOWN  (1 << 1)
// The pipe printed that a results event could not be sent.
#define USB_PIPE_REPORT_EVENT_FAILED  (1 << 2)
// The pipe printed that its slots or its pool could not be given back.
#define USB_PIPE_REPORT_UNMAP_FAILED  (1 << 3)

/**
 * @brief Takes the end of a slot transfer that ran on the controller. The
 * manager must have ended the device access, set the result code and the
 * byte count, and put the controller resources of the transfer away
 * (HCITransferFinalize). Stores the result for the client, or drops it when
 * a flush waits.
 *
 * @param transfer Slot transfer in USBTRANSFER_STATE_QUEUED.
 */
extern void
UsbPipeTransferEnded(
    _In_ UsbManagerTransfer_t* transfer);

/**
 * @brief Takes back a slot transfer that the controller driver gave up: it
 * was cancelled, its device was pulled, or it could not be queued. The
 * manager must have put its controller resources away. The slot gets no
 * result when a flush waits, OS_ENOENT when the device is gone and
 * OS_EDEVFAULT otherwise. Answers the flush once the last slot is back.
 *
 * @param transfer Slot transfer in USBTRANSFER_STATE_CLEANUP.
 */
extern void
UsbPipeTransferRetired(
    _In_ UsbManagerTransfer_t* transfer);

/**
 * @brief Sends the stored results of every pipe of the controller to its
 * client, one event per pipe and 32 results. The manager calls this at the
 * end of each pass over finished transfers, so the results of one pass
 * share an event. A result that cannot be sent is kept for the next call.
 *
 * @param controller Controller whose pipes are checked.
 */
extern void
UsbPipesSendResults(
    _In_ UsbManagerController_t* controller);

/**
 * @brief Answers the flush and close requests that waited for a results event
 * to leave, and a flush whose controller has stopped. Call after
 * UsbPipesSendResults, outside a walk over the pipes, as a close frees its
 * pipe.
 *
 * @param controller Controller whose pipes are checked.
 * @return true if at least one request was answered.
 */
extern bool
UsbPipesAnswerRequests(
    _In_ UsbManagerController_t* controller);

/**
 * @brief Marks the pipes of a pulled device as gone and takes back their
 * slots that are not on the hardware. The controller driver returns the ones
 * on the hardware itself. Call before HCIDeviceDetach, and
 * UsbManagerProcessTransfers after it.
 *
 * @param controller Controller the device was on.
 * @param address    Hub, port and device address of the device.
 */
extern void
UsbPipesDeviceDetached(
    _In_ UsbManagerController_t* controller,
    _In_ const USBAddress_t*     address);

/**
 * @brief Ends the pipes of a pulled device: sends the results that wait,
 * unmaps every slot and releases the pool. The records stay in the state
 * USB_PIPE_DETACHED until their clients flush or close them. The controller
 * must be done with the device. This sends events, so other jobs can run
 * meanwhile. A results event that cannot be sent is dropped, as its client is
 * gone.
 *
 * @param controller Controller the device was on.
 * @param address    Hub, port and device address of the device.
 * @return OS_EOK when no pipe of the device has a mapping left. OS_EBUSY when
 *         a pipe still has one, and the call must be made again.
 */
extern oserr_t
UsbPipesDetach(
    _In_ UsbManagerController_t* controller,
    _In_ const USBAddress_t*     address);

/**
 * @brief Ends the pipe of a slot transfer while the controller is taken
 * down: ends the device access of every slot, unmaps it and releases the
 * pool. The hardware must have stopped. The client gets one last results
 * event with OS_ENOENT for the slots that were queued. The record stays in
 * the state USB_PIPE_DETACHED.
 *
 * @param controller Controller of the pipe.
 * @param transfer   Any slot transfer of the pipe.
 * @return OS_EOK when all transfers of the pipe are gone. On any other value
 *         the pipe is kept and the call can be made again.
 */
extern oserr_t
UsbPipeDetachForTransfer(
    _In_ UsbManagerController_t* controller,
    _In_ UsbManagerTransfer_t*   transfer);

/**
 * @brief Frees the pipe records that are left when the controller itself goes
 * away. Every pipe should be in the state USB_PIPE_DETACHED. A pipe in another
 * state is freed with one warning, as its mappings are lost. A flush or a close
 * that waits is answered with OS_ENOENT.
 *
 * @param controller Controller whose transfers are all gone.
 */
extern void
UsbPipesDestroyAll(
    _In_ UsbManagerController_t* controller);

#endif //!__USB_PIPE_H__
