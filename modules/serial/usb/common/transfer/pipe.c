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
 * USB pipes, see pipe.h.
 */

//#define __TRACE
#define __need_minmax

#include <ddk/convert.h>
#include <ddk/dma.h>
#include <ddk/utils.h>
#include <os/convert/grants.h>
#include <os/handle.h>
#include <os/memory.h>
#include <os/shm.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include "../hci.h"
#include "pipe.h"

#include "ctt_usbhost_service_server.h"

extern gracht_server_t* __crt_get_module_server(void);

// The ID of the next pipe. A results event names its pipe by this ID alone,
// and a client can have pipes on several controllers of this driver, so the
// IDs are counted for the whole program and not per controller. ID 0 is
// never given out.
static _Atomic(uint32_t) g_nextPipeId = 1;

static bool
__IsFlushing(
    _In_ const UsbManagerPipe_t* pipe)
{
    return pipe->State == USB_PIPE_FLUSHING || pipe->State == USB_PIPE_GONE_FLUSHING;
}

static bool
__IsGone(
    _In_ const UsbManagerPipe_t* pipe)
{
    return pipe->State == USB_PIPE_GONE || pipe->State == USB_PIPE_GONE_FLUSHING;
}

// Finds the pipe with the given ID that the given client opened. A pipe of
// another client is not found, so no client can use it.
static UsbManagerPipe_t*
__FindPipe(
    _In_ UsbManagerController_t* controller,
    _In_ uint32_t                pipeId,
    _In_ gracht_conn_t           client)
{
    foreach(node, &controller->Pipes) {
        UsbManagerPipe_t* pipe = node->value;
        if (pipe->ID == pipeId && pipe->Client == client) {
            return pipe;
        }
    }
    return NULL;
}

// Stores the result of a slot and puts the slot at the end of the list of
// results that wait for the next event.
static void
__StoreResult(
    _In_ UsbManagerPipe_t*    pipe,
    _In_ uint32_t             slotIndex,
    _In_ oserr_t              status,
    _In_ enum USBTransferCode result,
    _In_ uint32_t             length)
{
    UsbManagerPipeSlot_t* slot = &pipe->Slots[slotIndex];

    slot->State  = USB_PIPE_SLOT_DONE;
    slot->Status = status;
    slot->Result = result;
    slot->Length = length;
    pipe->DoneQueue[(pipe->DoneHead + pipe->DoneCount) % pipe->SlotCount] = (uint16_t)slotIndex;
    pipe->DoneCount++;
}

// Gives the slots whose results were not sent back to the client without a
// result. A flush does this: the client asked for all of its slots.
static void
__DropResults(
    _In_ UsbManagerPipe_t* pipe)
{
    while (pipe->DoneCount != 0) {
        pipe->Slots[pipe->DoneQueue[pipe->DoneHead]].State = USB_PIPE_SLOT_IDLE;
        pipe->DoneHead = (pipe->DoneHead + 1) % pipe->SlotCount;
        pipe->DoneCount--;
    }
}

// Answers the flush that waits once no slot is in a transfer. Every device
// access of the pipe has ended by then, as a slot only leaves the queued
// state after the manager ended its access.
static void
__FinishFlushWhenEmpty(
    _In_ UsbManagerPipe_t* pipe)
{
    struct gracht_message* message = pipe->FlushMessage;

    if (!__IsFlushing(pipe) || pipe->QueuedCount != 0) {
        return;
    }

    __DropResults(pipe);
    pipe->Round++;
    pipe->State = pipe->State == USB_PIPE_GONE_FLUSHING ? USB_PIPE_GONE : USB_PIPE_OPEN;
    pipe->FlushMessage = NULL;
    if (ctt_usbhost_flush_pipe_response(message, OS_EOK, pipe->Round) != 0) {
        WARNING("USB pipe %u: the answer to its flush could not be sent", pipe->ID);
    }
    free(message);
}

// Sends the stored results of one pipe, oldest first. The slots are marked
// idle before the event leaves, as the client may name them again as soon as
// it has the event. When the event cannot be sent they go back to waiting.
static void
__SendResults(
    _In_ UsbManagerPipe_t* pipe)
{
    struct ctt_usb_pipe_result results[USB_PIPE_BATCH_MAX];
    UsbManagerPipeSlot_t*      slot;
    uint32_t                   count;
    uint32_t                   index;
    uint32_t                   i;

    while (pipe->DoneCount != 0) {
        count = MIN(pipe->DoneCount, USB_PIPE_BATCH_MAX);
        for (i = 0; i < count; i++) {
            index = pipe->DoneQueue[(pipe->DoneHead + i) % pipe->SlotCount];
            slot  = &pipe->Slots[index];
            results[i] = (struct ctt_usb_pipe_result) {
                .slot   = index,
                .status = slot->Status,
                .result = from_usbcode(slot->Result),
                .length = slot->Length
            };
            slot->State = USB_PIPE_SLOT_IDLE;
        }

        if (ctt_usbhost_event_pipe_results_single(__crt_get_module_server(), pipe->Client,
                pipe->ID, pipe->Round, &results[0], count) != 0) {
            for (i = 0; i < count; i++) {
                index = pipe->DoneQueue[(pipe->DoneHead + i) % pipe->SlotCount];
                pipe->Slots[index].State = USB_PIPE_SLOT_DONE;
            }
            if (!(pipe->Reports & USB_PIPE_REPORT_EVENT_FAILED)) {
                pipe->Reports |= USB_PIPE_REPORT_EVENT_FAILED;
                WARNING("USB pipe %u: a results event could not be sent, %u results are kept",
                        pipe->ID, pipe->DoneCount);
            }
            return;
        }
        pipe->DoneHead = (pipe->DoneHead + count) % pipe->SlotCount;
        pipe->DoneCount -= count;
    }
}

void
UsbPipesSendResults(
    _In_ UsbManagerController_t* controller)
{
    foreach(node, &controller->Pipes) {
        UsbManagerPipe_t* pipe = node->value;
        if (pipe->DoneCount != 0) {
            __SendResults(pipe);
        }
    }
}

void
UsbPipeTransferEnded(
    _In_ UsbManagerTransfer_t* transfer)
{
    UsbManagerPipe_t* pipe = transfer->Pipe;

    transfer->State = USBTRANSFER_STATE_COMPLETED;
    pipe->QueuedCount--;
    if (__IsFlushing(pipe)) {
        // The client asked for its slots back. A transfer that ended before
        // the controller stopped gets no result either.
        pipe->Slots[transfer->PipeSlot].State = USB_PIPE_SLOT_IDLE;
        __FinishFlushWhenEmpty(pipe);
        return;
    }
    __StoreResult(pipe, transfer->PipeSlot, OS_EOK, transfer->ResultCode,
        transfer->TData.Async.BytesTransferred);
}

void
UsbPipeTransferRetired(
    _In_ UsbManagerTransfer_t* transfer)
{
    UsbManagerPipe_t* pipe = transfer->Pipe;

    transfer->State = USBTRANSFER_STATE_COMPLETED;
    pipe->QueuedCount--;
    switch (pipe->State) {
        case USB_PIPE_FLUSHING:
        case USB_PIPE_GONE_FLUSHING:
            pipe->Slots[transfer->PipeSlot].State = USB_PIPE_SLOT_IDLE;
            break;
        case USB_PIPE_GONE:
            __StoreResult(pipe, transfer->PipeSlot, OS_ENOENT, USBTRANSFERCODE_INVALID, 0);
            break;
        case USB_PIPE_OPEN:
            __StoreResult(pipe, transfer->PipeSlot, OS_EDEVFAULT, USBTRANSFERCODE_INVALID, 0);
            break;
    }
    __FinishFlushWhenEmpty(pipe);
}

// Whether the controller driver has nothing of the transfer on the hardware,
// so that HCITransferDequeue takes it back at once.
static bool
__IsOffHardware(
    _In_ const UsbManagerTransfer_t* transfer)
{
    return !transfer->Dma.HardwareActive && transfer->RootElement == NULL;
}

void
UsbPipesDeviceDetached(
    _In_ UsbManagerController_t* controller,
    _In_ const USBAddress_t*     address)
{
    uint32_t i;
    oserr_t  oserr;

    foreach(node, &controller->Pipes) {
        UsbManagerPipe_t* pipe = node->value;
        if (pipe->Address.HubAddress != address->HubAddress ||
            pipe->Address.PortAddress != address->PortAddress ||
            pipe->Address.DeviceAddress != address->DeviceAddress || __IsGone(pipe)) {
            continue;
        }
        pipe->State = pipe->State == USB_PIPE_FLUSHING ? USB_PIPE_GONE_FLUSHING : USB_PIPE_GONE;

        // A transfer that still waits for the controller would be queued for
        // a device that no longer exists. Take those back here. The
        // controller driver returns the ones it has on the hardware.
        for (i = 0; i < pipe->SlotCount; i++) {
            UsbManagerPipeSlot_t* slot = &pipe->Slots[i];
            if (slot->State != USB_PIPE_SLOT_QUEUED || !__IsOffHardware(slot->Transfer)) {
                continue;
            }
            oserr = HCITransferDequeue(slot->Transfer);
            if (oserr != OS_EOK) {
                WARNING("USB pipe %u: slot %u of a pulled device could not be taken back: %u",
                        pipe->ID, i, oserr);
            }
        }
    }
}

// Ends the device access of one slot, unmaps it and frees its transfer
// record. The hardware must not use the slot any more. On failure the slot is
// kept as it is, so the call can be made again.
static oserr_t
__DestroySlot(
    _In_ UsbManagerController_t* controller,
    _In_ UsbManagerPipeSlot_t*   slot)
{
    UsbManagerTransfer_t* transfer = slot->Transfer;
    oserr_t               oserr;

    if (transfer == NULL) {
        return OS_EOK;
    }

    // Marked as cancelled, the controller driver frees every descriptor the
    // transfer may still have.
    transfer->ResultCode = USBTRANSFERCODE_CANCELLED;
    transfer->State      = USBTRANSFER_STATE_CLEANUP;
    oserr = HCITransferFinalize(controller, transfer, true);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = UsbTransferDmaDestroy(transfer);
    if (oserr != OS_EOK) {
        return oserr;
    }

    UsbManagerForgetTransferWork(transfer);
    list_remove(&controller->TransactionList, &transfer->ListHeader);
    free(transfer->Elements);
    free(transfer);
    slot->Transfer = NULL;
    return OS_EOK;
}

// Unmaps every slot of the pipe, releases the pool and frees the pipe. After
// OS_EOK this driver has no mapping of the client's memory left. On failure
// the pipe stays in the controller's list with the slots that are left.
static oserr_t
__DestroyPipe(
    _In_ UsbManagerController_t* controller,
    _In_ UsbManagerPipe_t*       pipe)
{
    uint32_t i;
    oserr_t  oserr;

    // From here on the pipe takes no request. If a step below fails, some
    // slots have no transfer record left, and the pipe only waits for the
    // next call.
    pipe->State = USB_PIPE_GONE;
    for (i = 0; pipe->Slots != NULL && i < pipe->SlotCount; i++) {
        oserr = __DestroySlot(controller, &pipe->Slots[i]);
        if (oserr != OS_EOK) {
            WARNING("USB pipe %u: slot %u could not be unmapped: %u", pipe->ID, i, oserr);
            return oserr;
        }
    }

    if (pipe->Pool.ID != UUID_INVALID) {
        oserr = SHMRelease(&pipe->Pool);
        if (oserr != OS_EOK) {
            WARNING("USB pipe %u: its pool could not be released: %u", pipe->ID, oserr);
            return oserr;
        }
        pipe->Pool.ID = UUID_INVALID;
    }

    list_remove(&controller->Pipes, &pipe->Header);
    free(pipe->FlushMessage);
    free(pipe->DoneQueue);
    free(pipe->Slots);
    free(pipe);
    return OS_EOK;
}

oserr_t
UsbPipeDestroyForTransfer(
    _In_ UsbManagerController_t* controller,
    _In_ UsbManagerTransfer_t*   transfer)
{
    UsbManagerPipe_t* pipe = transfer->Pipe;
    uint32_t   i;

    // The controller has stopped, so no slot comes back through a transfer
    // event. Tell the client once, before the pipe is gone, that its queued
    // slots are free again.
    if (!__IsGone(pipe)) {
        pipe->State = USB_PIPE_GONE;
        for (i = 0; i < pipe->SlotCount; i++) {
            if (pipe->Slots[i].State == USB_PIPE_SLOT_QUEUED) {
                pipe->QueuedCount--;
                __StoreResult(pipe, i, OS_ENOENT, USBTRANSFERCODE_INVALID, 0);
            }
        }
        __SendResults(pipe);
    }
    return __DestroyPipe(controller, pipe);
}

// Creates the transfer record of one slot and maps the slot for the
// controller. The record joins the controller's transfer list, so the
// teardown of the controller finds it.
static oserr_t
__CreateSlot(
    _In_ UsbManagerController_t*    controller,
    _In_ UsbManagerPipe_t*          pipe,
    _In_ const struct ctt_usb_pipe* description,
    _In_ uint32_t                   slotIndex)
{
    UsbManagerTransfer_t* transfer;
    int                   elementCount;
    oserr_t               oserr;

    // The record ends with room for one message header, which stays zero.
    // Code that looks through the transfer list reads the client from it.
    transfer = calloc(1, sizeof(UsbManagerTransfer_t) + sizeof(struct gracht_message));
    if (transfer == NULL) {
        return OS_EOOM;
    }

    ELEMENT_INIT(&transfer->ListHeader, 0, transfer);
    transfer->ID            = UUID_INVALID;
    transfer->DeviceID      = pipe->DeviceID;
    transfer->Type          = USBTRANSFER_TYPE_BULK;
    transfer->Speed         = (enum USBSpeed)description->speed;
    transfer->Direction     = pipe->Direction;
    transfer->Address       = pipe->Address;
    transfer->MaxPacketSize = description->max_packet_size;
    transfer->MaxBurst      = description->max_burst;
    transfer->Flags         = __USBTRANSFER_FLAG_SILENT;
    transfer->State         = USBTRANSFER_STATE_COMPLETED;
    transfer->Pipe          = pipe;
    transfer->PipeSlot      = slotIndex;

    // Every slot shares the pipe's view of the pool. Only the pipe releases it.
    transfer->SHMHandle        = pipe->Pool;
    transfer->Dma.Context      = controller->DmaContext;
    transfer->Dma.PacketPool   = controller->BouncePool;
    transfer->Dma.BufferOffset = (size_t)pipe->PoolOffset + ((size_t)slotIndex * pipe->SlotSize);
    transfer->Dma.BufferLength = pipe->SlotSize;
    transfer->Dma.Length       = pipe->SlotSize;

    pipe->Slots[slotIndex].Transfer = transfer;
    list_append(&controller->TransactionList, &transfer->ListHeader);

    oserr = DMAMapSHM(
        controller->DmaContext,
        &pipe->Pool,
        transfer->Dma.BufferOffset,
        pipe->SlotSize,
        pipe->Direction == USBTRANSFER_DIRECTION_IN ? DMAFromDevice : DMAToDevice,
        NULL,
        &transfer->Dma.Mapping
    );
    if (oserr != OS_EOK) {
        return oserr;
    }
    transfer->Dma.Segments = DMAMappingSegments(transfer->Dma.Mapping, &transfer->Dma.SegmentCount);

    // A transfer of the whole slot needs the most elements a request can
    // need. The storage is allocated once, for that many.
    oserr = HCITransferElementsNeeded(transfer, pipe->SlotSize, pipe->Direction, &elementCount);
    if (oserr != OS_EOK) {
        return oserr;
    }

    transfer->Elements = calloc((size_t)elementCount, sizeof(struct TransferElement));
    if (transfer->Elements == NULL) {
        return OS_EOOM;
    }
    transfer->ElementCapacity = elementCount;
    return OS_EOK;
}

// Checks the description of a pipe against the limits of this file and the
// pool the client shared. Every slot must lie within one memory page, so the
// controller gets one address per slot.
static oserr_t
__CheckDescription(
    _In_ const struct ctt_usb_pipe* description,
    _In_ const SHMTransfer_t*       pool)
{
    size_t       pageSize = MemoryPageSize();
    uint64_t     bytes;
    unsigned int scope;

    if (description->slot_size == 0 || description->slot_size > pageSize ||
        description->slot_count == 0 || description->slot_count > USB_PIPE_SLOTS_MAX) {
        return OS_EINVALPARAMS;
    }
    if (description->max_packet_size == 0 || (description->endpoint_address & 0x0F) == 0) {
        return OS_EINVALPARAMS;
    }
    if (description->direction != CTT_USB_TRANSFER_DIRECTION_IN &&
        description->direction != CTT_USB_TRANSFER_DIRECTION_OUT) {
        return OS_EINVALPARAMS;
    }
    if ((unsigned int)description->speed > CTT_USB_SPEED_SUPER_PLUS) {
        return OS_EINVALPARAMS;
    }

    bytes = (uint64_t)description->slot_size * description->slot_count;
    if (bytes > __SHMTransferLength(pool)) {
        return OS_EINVALPARAMS;
    }

    // Slots follow each other without a gap. When the first slot and the
    // slot size both fit the page size, no slot crosses a page.
    if (pageSize % description->slot_size != 0 || pool->RelativeOffset % description->slot_size != 0) {
        return OS_EINVALPARAMS;
    }

    // The controller writes into the slots of an IN pipe and reads the slots
    // of an OUT pipe. The client's token must allow that.
    scope = description->direction == CTT_USB_TRANSFER_DIRECTION_IN ?
        GrantTokenScopeWrite : GrantTokenScopeRead;
    if ((pool->Token.Options.Scope & scope) != scope) {
        return OS_EPERMISSIONS;
    }
    return OS_EOK;
}

// Whether the controller already has a pipe on the endpoint of the
// description. An endpoint carries one pipe.
static bool
__EndpointHasPipe(
    _In_ UsbManagerController_t*    controller,
    _In_ const struct ctt_usb_pipe* description)
{
    foreach(node, &controller->Pipes) {
        UsbManagerPipe_t* pipe = node->value;
        if (pipe->Address.HubAddress == description->hub_address &&
            pipe->Address.PortAddress == description->port_address &&
            pipe->Address.DeviceAddress == description->device_address &&
            pipe->Address.EndpointAddress == (description->endpoint_address & 0x0F) &&
            pipe->Direction == (enum USBTransferDirection)description->direction && !__IsGone(pipe)) {
            return true;
        }
    }
    return false;
}

static oserr_t
__OpenPipe(
    _In_  UsbManagerController_t*    controller,
    _In_  gracht_conn_t              client,
    _In_  const struct ctt_usb_pipe* description,
    _Out_ UsbManagerPipe_t**         pipeOut)
{
    SHMTransfer_t     pool;
    UsbManagerPipe_t* pipe;
    uint32_t          i;
    oserr_t           oserr;

    oserr = __FromSysSHMTransfer(&description->pool, &pool);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = __CheckDescription(description, &pool);
    if (oserr != OS_EOK) {
        return oserr;
    }

    if (__EndpointHasPipe(controller, description)) {
        return OS_EEXISTS;
    }

    pipe = calloc(1, sizeof(UsbManagerPipe_t));
    if (pipe == NULL) {
        return OS_EOOM;
    }

    ELEMENT_INIT(&pipe->Header, 0, pipe);
    pipe->ID         = atomic_fetch_add(&g_nextPipeId, 1);
    pipe->DeviceID   = controller->Device->Id;
    pipe->Client     = client;
    pipe->State      = USB_PIPE_OPEN;
    pipe->Address    = (USBAddress_t) {
        description->hub_address, description->port_address,
        description->device_address, description->endpoint_address & 0x0F
    };
    pipe->Direction  = (enum USBTransferDirection)description->direction;
    pipe->Pool.ID    = UUID_INVALID;
    pipe->PoolOffset = pool.RelativeOffset;
    pipe->SlotSize   = description->slot_size;
    pipe->SlotCount  = description->slot_count;
    list_append(&controller->Pipes, &pipe->Header);

    pipe->Slots     = calloc(pipe->SlotCount, sizeof(UsbManagerPipeSlot_t));
    pipe->DoneQueue = calloc(pipe->SlotCount, sizeof(uint16_t));
    if (pipe->Slots == NULL || pipe->DoneQueue == NULL) {
        (void)__DestroyPipe(controller, pipe);
        return OS_EOOM;
    }

    oserr = SHMAttachToken(&pool.Token, &pipe->Pool);
    if (oserr != OS_EOK) {
        WARNING("USB pipe %u: attaching the client's pool failed: %u", pipe->ID, oserr);
        pipe->Pool.ID = UUID_INVALID;
        (void)__DestroyPipe(controller, pipe);
        return oserr;
    }

    for (i = 0; i < pipe->SlotCount; i++) {
        oserr = __CreateSlot(controller, pipe, description, i);
        if (oserr != OS_EOK) {
            WARNING("USB pipe %u: slot %u of %u could not be mapped: %u",
                    pipe->ID, i, pipe->SlotCount, oserr);
            // A slot that cannot be unmapped again keeps the pipe in the
            // list, closed for requests, until the controller is taken down.
            (void)__DestroyPipe(controller, pipe);
            return oserr;
        }
    }

    *pipeOut = pipe;
    return OS_EOK;
}

void
ctt_usbhost_open_pipe_invocation(
    _In_ struct gracht_message*     message,
    _In_ const uuid_t               deviceId,
    _In_ const struct ctt_usb_pipe* description)
{
    UsbManagerController_t* controller = UsbManagerGetController(deviceId);
    UsbManagerPipe_t*       pipe = NULL;
    uint32_t                slotLimit = 0;
    oserr_t                 oserr;

    if (controller == NULL || controller->State.Phase >= USB_CONTROLLER_DESTROY_PENDING) {
        ctt_usbhost_open_pipe_response(message, OS_ENOENT, 0, 0);
        return;
    }

    oserr = HCIPipeSlotLimit(controller, &slotLimit);
    if (oserr != OS_EOK) {
        ctt_usbhost_open_pipe_response(message, oserr, 0, 0);
        return;
    }

    // The results of the pipe go to this client as events, and the server
    // can only send an event to a client it has registered.
    if (gracht_server_register_client(message) != 0) {
        WARNING("USB pipes: the client of a new pipe could not be registered for events");
        ctt_usbhost_open_pipe_response(message, OS_EUNKNOWN, 0, 0);
        return;
    }

    // Mapping the slots makes one kernel call each. Keep the controller from
    // being taken down in between.
    controller->State.OperationsInFlight++;
    oserr = __OpenPipe(controller, message->client, description, &pipe);
    controller->State.OperationsInFlight--;
    if (oserr != OS_EOK) {
        ctt_usbhost_open_pipe_response(message, oserr, 0, 0);
        return;
    }

    DEBUG("USB pipe %u: device %u endpoint %u %s, %u slots of %u bytes, up to %u at once",
          pipe->ID, pipe->Address.DeviceAddress, pipe->Address.EndpointAddress,
          pipe->Direction == USBTRANSFER_DIRECTION_IN ? "in" : "out",
          pipe->SlotCount, pipe->SlotSize, slotLimit);
    ctt_usbhost_open_pipe_response(message, OS_EOK, pipe->ID, slotLimit);
}

// Queues the transfer of one request. A request the pipe cannot take ends in
// a result with an error status, with two exceptions that get one log line
// per pipe and no result: a slot the pipe does not have cannot be named in a
// result, and a slot that is in a transfer gets the result of that transfer.
static void
__SubmitRequest(
    _In_ UsbManagerPipe_t*                  pipe,
    _In_ const struct ctt_usb_pipe_request* request,
    _In_ oserr_t                            refusal)
{
    UsbManagerTransfer_t* transfer;
    UsbManagerPipeSlot_t* slot;
    int                   elementCount;
    oserr_t               oserr;

    if (request->slot >= pipe->SlotCount) {
        if (!(pipe->Reports & USB_PIPE_REPORT_SLOT_UNKNOWN)) {
            pipe->Reports |= USB_PIPE_REPORT_SLOT_UNKNOWN;
            WARNING("USB pipe %u: a request names slot %u of %u, it is dropped",
                    pipe->ID, request->slot, pipe->SlotCount);
        }
        return;
    }

    slot = &pipe->Slots[request->slot];
    if (slot->State != USB_PIPE_SLOT_IDLE) {
        if (!(pipe->Reports & USB_PIPE_REPORT_SLOT_QUEUED)) {
            pipe->Reports |= USB_PIPE_REPORT_SLOT_QUEUED;
            WARNING("USB pipe %u: a request names slot %u, which is in a transfer, it is dropped",
                    pipe->ID, request->slot);
        }
        return;
    }

    if (refusal != OS_EOK) {
        __StoreResult(pipe, request->slot, refusal, USBTRANSFERCODE_INVALID, 0);
        return;
    }

    if (request->length == 0 || request->offset > pipe->SlotSize ||
        request->length > pipe->SlotSize - request->offset) {
        __StoreResult(pipe, request->slot, OS_EINVALPARAMS, USBTRANSFERCODE_INVALID, 0);
        return;
    }

    // Point the kept transfer record at the bytes of this request and clear
    // what its last use left behind.
    transfer = slot->Transfer;
    transfer->Dma.MappingOffset = request->offset;
    transfer->Dma.Length        = request->length;
    transfer->ResultCode        = USBTRANSFERCODE_INVALID;
    transfer->Flags            &= ~(__USBTRANSFER_FLAG_SHORT | __USBTRANSFER_FLAG_NOTIFIED);
    transfer->TData.Async.BytesTransferred  = 0;
    transfer->TData.Async.ElementsCompleted = 0;

    oserr = HCITransferElementsNeeded(transfer, request->length, pipe->Direction, &elementCount);
    if (oserr != OS_EOK || elementCount > transfer->ElementCapacity) {
        __StoreResult(pipe, request->slot, oserr != OS_EOK ? oserr : OS_EINVALPARAMS,
            USBTRANSFERCODE_INVALID, 0);
        return;
    }
    transfer->ElementCount = elementCount;
    memset(transfer->Elements, 0, (size_t)elementCount * sizeof(struct TransferElement));
    HCITransferElementFill(transfer, request->length, pipe->Direction);

    slot->State = USB_PIPE_SLOT_QUEUED;
    pipe->QueuedCount++;

    // Queueing can yield in the kernel call that starts the device access.
    // Submitting keeps the manager from touching the transfer meanwhile.
    transfer->Submitting = true;
    oserr = HCITransferQueue(transfer);
    transfer->Submitting = false;
    if (oserr != OS_EOK) {
        transfer->State = USBTRANSFER_STATE_COMPLETED;
        pipe->QueuedCount--;
        __StoreResult(pipe, request->slot, oserr, USBTRANSFERCODE_INVALID, 0);
    }
}

void
ctt_usbhost_submit_pipe_invocation(
    _In_ struct gracht_message*             message,
    _In_ const uuid_t                       deviceId,
    _In_ const uint32_t                     pipeId,
    _In_ const struct ctt_usb_pipe_request* requests,
    _In_ const uint32_t                     requests_count)
{
    UsbManagerController_t* controller = UsbManagerGetController(deviceId);
    UsbManagerPipe_t*       pipe;
    oserr_t                 refusal = OS_EOK;
    uint32_t                i;

    // The message has no answer. A request for a pipe that does not exist
    // cannot get a result either, as a result names its pipe.
    if (controller == NULL || controller->State.Phase >= USB_CONTROLLER_DESTROY_PENDING) {
        return;
    }

    pipe = __FindPipe(controller, pipeId, message->client);
    if (pipe == NULL) {
        return;
    }

    if (__IsGone(pipe)) {
        refusal = OS_ENOENT;
    } else if (__IsFlushing(pipe)) {
        refusal = OS_EBUSY;
    }

    // All requests of the message go to one endpoint. The controller hears
    // about them once, after the last one.
    controller->State.OperationsInFlight++;
    HCITransferBatchBegin(controller);
    for (i = 0; i < requests_count; i++) {
        __SubmitRequest(pipe, &requests[i], i < USB_PIPE_BATCH_MAX ? refusal : OS_EINVALPARAMS);
    }
    HCITransferBatchEnd(controller);
    controller->State.OperationsInFlight--;

    // Results of refused requests leave at once. The results of transfers
    // follow from the manager's pass over finished transfers.
    if (pipe->DoneCount != 0) {
        __SendResults(pipe);
    }
}

void
ctt_usbhost_flush_pipe_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint32_t         pipeId)
{
    UsbManagerController_t* controller = UsbManagerGetController(deviceId);
    struct gracht_message*  deferred;
    UsbManagerPipe_t*       pipe;
    uint32_t                i;
    oserr_t                 oserr;

    if (controller == NULL || controller->State.Phase >= USB_CONTROLLER_DESTROY_PENDING) {
        ctt_usbhost_flush_pipe_response(message, OS_ENOENT, 0);
        return;
    }

    pipe = __FindPipe(controller, pipeId, message->client);
    if (pipe == NULL) {
        ctt_usbhost_flush_pipe_response(message, OS_ENOENT, 0);
        return;
    }

    if (__IsFlushing(pipe)) {
        ctt_usbhost_flush_pipe_response(message, OS_EBUSY, pipe->Round);
        return;
    }

    // Nothing is in a transfer: only the results that were not sent have to go.
    if (pipe->QueuedCount == 0) {
        __DropResults(pipe);
        pipe->Round++;
        ctt_usbhost_flush_pipe_response(message, OS_EOK, pipe->Round);
        return;
    }

    deferred = malloc(GRACHT_MESSAGE_DEFERRABLE_SIZE(message));
    if (deferred == NULL) {
        ctt_usbhost_flush_pipe_response(message, OS_EOOM, pipe->Round);
        return;
    }
    gracht_server_defer_message(message, deferred);
    pipe->FlushMessage = deferred;
    pipe->State = pipe->State == USB_PIPE_GONE ? USB_PIPE_GONE_FLUSHING : USB_PIPE_FLUSHING;

    // Each slot comes back through UsbPipeTransferEnded or
    // UsbPipeTransferRetired, and the last one answers the flush. That can
    // happen inside this loop, when no slot is on the hardware.
    controller->State.OperationsInFlight++;
    for (i = 0; i < pipe->SlotCount; i++) {
        if (pipe->Slots[i].State != USB_PIPE_SLOT_QUEUED) {
            continue;
        }
        oserr = HCITransferDequeue(pipe->Slots[i].Transfer);
        if (oserr != OS_EOK) {
            WARNING("USB pipe %u: slot %u could not be taken back for a flush: %u",
                    pipe->ID, i, oserr);
        }
    }
    controller->State.OperationsInFlight--;
}

void
ctt_usbhost_close_pipe_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const uint32_t         pipeId)
{
    UsbManagerController_t* controller = UsbManagerGetController(deviceId);
    UsbManagerPipe_t*       pipe;
    oserr_t                 oserr;

    if (controller == NULL || controller->State.Phase >= USB_CONTROLLER_DESTROY_PENDING) {
        ctt_usbhost_close_pipe_response(message, OS_ENOENT);
        return;
    }

    pipe = __FindPipe(controller, pipeId, message->client);
    if (pipe == NULL) {
        ctt_usbhost_close_pipe_response(message, OS_ENOENT);
        return;
    }

    // The controller may still read or write a slot that is in a transfer.
    if (pipe->QueuedCount != 0 || __IsFlushing(pipe)) {
        ctt_usbhost_close_pipe_response(message, OS_EBUSY);
        return;
    }

    DEBUG("USB pipe %u: closing", pipe->ID);
    controller->State.OperationsInFlight++;
    oserr = __DestroyPipe(controller, pipe);
    controller->State.OperationsInFlight--;
    ctt_usbhost_close_pipe_response(message, oserr);
}
