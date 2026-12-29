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
 * The bulk pipes of an adapter. See pipes.h.
 */

#include <ddk/utils.h>
#include <string.h>

#include "events.h"
#include "pipes.h"

// A batch is sent when the client's batch ends, and it only holds slots
// that count as in flight. So it never needs more room than one message has.
_Static_assert(USBCDC_IN_FLIGHT_MAX <= USB_PIPE_REQUESTS_MAX,
               "the slots in flight of a pipe must fit into one request message");

static bool
__IsIn(
    _In_ const UsbCdcPipe_t* pipe)
{
    return (pipe->Endpoint.Address & USB_ENDPOINT_ADDRESS_IN) != 0;
}

// The direction of a pipe for log lines.
static const char*
__Name(
    _In_ const UsbCdcPipe_t* pipe)
{
    return __IsIn(pipe) ? "bulk IN" : "bulk OUT";
}

// Puts every slot back to idle and empties the waiting list and the batch.
// The fields the event loop job reads are cleared by the caller, with the
// events lock held.
static void
__ResetSlots(
    _In_ UsbCdcPipe_t* pipe)
{
    memset(&pipe->Slots[0], 0, sizeof(pipe->Slots));
    pipe->WaitingHead   = 0;
    pipe->WaitingCount  = 0;
    pipe->BatchCount    = 0;
    pipe->InFlight      = 0;
    pipe->FailureStreak = 0;
    pipe->Health        = USBCDC_PIPE_HEALTHY;
}

// Forgets every result that is expected or has arrived. The caller holds the
// events lock.
static void
__ForgetResults(
    _In_ UsbCdcPipe_t* pipe)
{
    memset(&pipe->Expected[0], 0, sizeof(pipe->Expected));
    pipe->ResultsHead  = 0;
    pipe->ResultsCount = 0;
}

oserr_t
UsbCdcPipeOpen(
    _In_ UsbCdcPipe_t*                    pipe,
    _In_ usb_device_context_t*            deviceContext,
    _In_ const struct EthernetPoolMemory* memory,
    _In_ uint32_t                         inFlightMax)
{
    UsbPipeDescription_t description = {
        .EndpointAddress = pipe->Endpoint.Address,
        .MaxPacketSize = pipe->Endpoint.MaxPacketSize,
        .MaxBurst = pipe->Endpoint.MaxBurst,
        .PoolHandle = memory->Handle,
        .PoolOffset = memory->Offset,
        .SlotSize = memory->SlotSize,
        .SlotCount = memory->SlotCount
    };
    UsbPipe_t opened;
    oserr_t   status;

    if (pipe->State != USBCDC_PIPE_CLOSED) {
        return OS_EBUSY;
    }
    if (memory->SlotCount == 0 || memory->SlotCount > ETHERNET_SLOTS || inFlightMax == 0) {
        return OS_EINVALPARAMS;
    }

    status = UsbPipeOpen(deviceContext, &description, &opened);
    if (status == OS_ETIMEOUT) {
        // The controller driver may have opened the pipe after all.
        pipe->State = USBCDC_PIPE_UNKNOWN;
        return status;
    }
    if (status != OS_EOK) {
        return status;
    }

    __ResetSlots(pipe);
    pipe->InFlightLimit = inFlightMax < opened.SlotLimit ? inFlightMax : opened.SlotLimit;
    pipe->Reports       = 0;

    // A new pipe of the controller driver starts in round 0.
    UsbCdcEventsLock();
    __ForgetResults(pipe);
    pipe->Pipe           = opened;
    pipe->Round          = 0;
    pipe->SlotCount      = memory->SlotCount;
    pipe->DroppedResults = 0;
    pipe->State          = USBCDC_PIPE_OPEN;
    UsbCdcEventsUnlock();
    return OS_EOK;
}

// Flushes the pipe at the controller driver and starts the new round.
// OS_ENOENT is passed on: the controller driver no longer has the pipe.
static oserr_t
__Flush(
    _In_ UsbCdcPipe_t* pipe)
{
    uint32_t round;
    oserr_t  status;

    status = UsbPipeFlush(&pipe->Pipe, &round);
    if (status != OS_EOK) {
        return status;
    }

    // No slot is with the controller now. Results that are on their way
    // carry the old round and are dropped when they arrive.
    UsbCdcEventsLock();
    __ForgetResults(pipe);
    pipe->Round = round;
    UsbCdcEventsUnlock();
    return OS_EOK;
}

oserr_t
UsbCdcPipeFlush(
    _In_ UsbCdcPipe_t* pipe)
{
    oserr_t status;

    if (pipe->State != USBCDC_PIPE_OPEN) {
        return OS_ENOENT;
    }

    status = __Flush(pipe);
    if (status != OS_EOK) {
        return status;
    }

    // Every slot that was batched or sent is with the driver again.
    pipe->BatchCount   = 0;
    pipe->InFlight     = 0;
    pipe->WaitingHead  = 0;
    pipe->WaitingCount = 0;
    for (uint32_t i = 0; i < pipe->SlotCount; i++) {
        if (pipe->Slots[i].State == USBCDC_SLOT_IDLE) {
            continue;
        }
        pipe->Slots[i].State = USBCDC_SLOT_WAITING;
        pipe->Waiting[pipe->WaitingCount++] = (uint16_t)i;
    }
    return OS_EOK;
}

void
UsbCdcPipeForget(
    _In_ UsbCdcPipe_t* pipe)
{
    UsbCdcEventsLock();
    __ForgetResults(pipe);
    pipe->State = USBCDC_PIPE_CLOSED;
    pipe->Pipe  = (UsbPipe_t) { 0 };
    UsbCdcEventsUnlock();
    __ResetSlots(pipe);
}

oserr_t
UsbCdcPipeClose(
    _In_ UsbCdcPipe_t* pipe)
{
    oserr_t status;

    if (pipe->State == USBCDC_PIPE_CLOSED) {
        return OS_EOK;
    }
    if (pipe->State == USBCDC_PIPE_UNKNOWN) {
        // The controller driver may hold the pool, and there is no ID to
        // close the pipe with. This can never report success.
        return OS_ETIMEOUT;
    }

    // OS_ENOENT from either request means the controller driver has no such
    // pipe, and so no mapping of the pool. That is as good as a close.
    status = __Flush(pipe);
    if (status != OS_EOK && status != OS_ENOENT) {
        return status;
    }
    if (status == OS_EOK) {
        status = UsbPipeClose(&pipe->Pipe);
        if (status != OS_EOK && status != OS_ENOENT) {
            return status;
        }
    }

    UsbCdcPipeForget(pipe);
    return OS_EOK;
}

bool
UsbCdcPipeHasRoom(
    _In_ const UsbCdcPipe_t* pipe)
{
    return pipe->State == USBCDC_PIPE_OPEN && pipe->Health == USBCDC_PIPE_HEALTHY &&
           pipe->InFlight < pipe->InFlightLimit;
}

void
UsbCdcPipeWait(
    _In_ UsbCdcPipe_t*   pipe,
    _In_ uint32_t        slotIndex,
    _In_ EthernetSlot_t* packet)
{
    struct UsbCdcSlot* slot;

    // A slot waits at most once, so the list has room for every slot.
    if (slotIndex >= ETHERNET_SLOTS || pipe->Slots[slotIndex].State != USBCDC_SLOT_IDLE) {
        return;
    }

    slot = &pipe->Slots[slotIndex];
    slot->Packet = packet;
    slot->State  = USBCDC_SLOT_WAITING;
    pipe->Waiting[(pipe->WaitingHead + pipe->WaitingCount) % ETHERNET_SLOTS] = (uint16_t)slotIndex;
    pipe->WaitingCount++;
}

EthernetSlot_t*
UsbCdcPipeNextWaiting(
    _In_ UsbCdcPipe_t* pipe)
{
    struct UsbCdcSlot* slot;

    if (pipe->WaitingCount == 0) {
        return NULL;
    }

    slot = &pipe->Slots[pipe->Waiting[pipe->WaitingHead]];
    pipe->WaitingHead = (pipe->WaitingHead + 1) % ETHERNET_SLOTS;
    pipe->WaitingCount--;
    slot->State = USBCDC_SLOT_IDLE;
    return slot->Packet;
}

oserr_t
UsbCdcPipeBatch(
    _In_ UsbCdcPipe_t*                      pipe,
    _In_ EthernetSlot_t*                    packet,
    _In_ const struct ctt_usb_pipe_request* request)
{
    struct UsbCdcSlot* slot;

    if (!UsbCdcPipeHasRoom(pipe)) {
        return OS_EBUSY;
    }
    if (request->slot >= pipe->SlotCount || pipe->Slots[request->slot].State != USBCDC_SLOT_IDLE) {
        return OS_EINVALPARAMS;
    }

    slot = &pipe->Slots[request->slot];
    slot->Packet = packet;
    slot->State  = USBCDC_SLOT_BATCHED;
    pipe->Batch[pipe->BatchCount++] = *request;
    pipe->InFlight++;
    return OS_EOK;
}

// Gives every slot of a batch that could not be sent a result with the
// error. The worker handles them like the results of an event.
static void
__FailBatch(
    _In_ UsbCdcPipe_t* pipe,
    _In_ uint32_t      count,
    _In_ oserr_t       status)
{
    UsbCdcEventsLock();
    for (uint32_t i = 0; i < count; i++) {
        uint32_t slotIndex = pipe->Batch[i].slot;

        pipe->Expected[slotIndex / 32] &= ~(1U << (slotIndex % 32));
        pipe->Slots[slotIndex].Result = (struct ctt_usb_pipe_result) {
            .slot = slotIndex,
            .status = status
        };
        pipe->Results[(pipe->ResultsHead + pipe->ResultsCount) % ETHERNET_SLOTS] = (uint16_t)slotIndex;
        pipe->ResultsCount++;
    }
    UsbCdcEventsWakeWorker();
    UsbCdcEventsUnlock();
}

void
UsbCdcPipeSend(
    _In_ UsbCdcPipe_t* pipe)
{
    uint32_t count = pipe->BatchCount;
    oserr_t  status;

    if (count == 0) {
        return;
    }

    // A result can arrive before UsbPipeSubmit returns, so the slots are
    // marked as expected first.
    UsbCdcEventsLock();
    for (uint32_t i = 0; i < count; i++) {
        uint32_t slotIndex = pipe->Batch[i].slot;

        pipe->Slots[slotIndex].State = USBCDC_SLOT_SENT;
        pipe->Expected[slotIndex / 32] |= 1U << (slotIndex % 32);
    }
    UsbCdcEventsUnlock();

    status = UsbPipeSubmit(&pipe->Pipe, &pipe->Batch[0], count);
    if (status != OS_EOK) {
        if (!(pipe->Reports & USBCDC_PIPE_REPORT_SEND)) {
            pipe->Reports |= USBCDC_PIPE_REPORT_SEND;
            WARNING("USB CDC: a message of %u requests for the %s pipe could not be sent: %u",
                    count, __Name(pipe), status);
        }
        __FailBatch(pipe, count, status);
    }
    pipe->BatchCount = 0;
}

uint32_t
UsbCdcPipeTakeResults(
    _In_  UsbCdcPipe_t* pipe,
    _Out_ uint16_t*     slotIndices,
    _In_  uint32_t      capacity)
{
    uint32_t count = 0;
    uint32_t dropped;

    UsbCdcEventsLock();
    while (pipe->ResultsCount != 0 && count < capacity) {
        slotIndices[count++] = pipe->Results[pipe->ResultsHead];
        pipe->ResultsHead = (pipe->ResultsHead + 1) % ETHERNET_SLOTS;
        pipe->ResultsCount--;
    }
    dropped = pipe->DroppedResults;
    UsbCdcEventsUnlock();

    // The event loop job only counts what it drops. A result of an old
    // round is expected after a flush, so this is logged once and as a
    // warning only.
    if (dropped != 0 && !(pipe->Reports & USBCDC_PIPE_REPORT_DROPPED)) {
        pipe->Reports |= USBCDC_PIPE_REPORT_DROPPED;
        WARNING("USB CDC: %u results of the %s pipe named an old round or a slot that was not sent, "
                "they were dropped", dropped, __Name(pipe));
    }
    return count;
}

EthernetSlot_t*
UsbCdcPipeFinish(
    _In_  UsbCdcPipe_t*               pipe,
    _In_  uint32_t                    slotIndex,
    _Out_ struct ctt_usb_pipe_result* resultOut)
{
    struct UsbCdcSlot* slot = &pipe->Slots[slotIndex];

    *resultOut = slot->Result;
    slot->State = USBCDC_SLOT_IDLE;
    pipe->InFlight--;
    return slot->Packet;
}

bool
UsbCdcPipeStoreResults(
    _In_ UsbCdcPipe_t*                     pipe,
    _In_ uint32_t                          round,
    _In_ const struct ctt_usb_pipe_result* results,
    _In_ uint32_t                          count)
{
    bool stored = false;

    if (pipe->State != USBCDC_PIPE_OPEN || round != pipe->Round) {
        pipe->DroppedResults += count;
        return false;
    }

    for (uint32_t i = 0; i < count; i++) {
        uint32_t slotIndex = results[i].slot;
        uint32_t bit;

        // The Expected bit is set once per sent slot and cleared here, so a
        // slot gets at most one result per send and the list cannot overflow.
        if (slotIndex >= pipe->SlotCount) {
            pipe->DroppedResults++;
            continue;
        }
        bit = 1U << (slotIndex % 32);
        if (!(pipe->Expected[slotIndex / 32] & bit)) {
            pipe->DroppedResults++;
            continue;
        }

        pipe->Expected[slotIndex / 32] &= ~bit;
        pipe->Slots[slotIndex].Result = results[i];
        pipe->Results[(pipe->ResultsHead + pipe->ResultsCount) % ETHERNET_SLOTS] = (uint16_t)slotIndex;
        pipe->ResultsCount++;
        stored = true;
    }
    return stored;
}
