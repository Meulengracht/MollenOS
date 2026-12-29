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
 * One USB CDC Ethernet adapter: its creation and destruction, and the
 * callbacks the shared Ethernet code calls with the adapter lock held.
 *
 * A callback may wait for an answer of the USB host controller driver while
 * it holds the adapter lock. That is safe because the event loop job, which
 * delivers the answers, never takes that lock (see events.h).
 */

#include <ddk/utils.h>
#include <ds/mstring.h>
#include <os/usched/usched.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "usb-cdc.h"

// What the driver asks of the client's packet pools. Frames start on a
// multiple of 64 bytes, so a receive transfer covers whole cache lines and
// the kernel has no reason to copy it on a machine whose devices are not
// cache coherent. The adapter needs a few receive slots before it starts.
#define USBCDC_BUFFER_ALIGNMENT 64U
#define USBCDC_MIN_RX_SLOTS     4U

// Results in a row that may fail on one pipe before the session is told that
// the adapter is broken. A good transfer starts the count again.
#define USBCDC_FAILURE_LIMIT 8U

// How long the fault of a pulled adapter waits for the removal of the device. A
// removal comes within 20 ms on QEMU. A detach that needs longer than this delays
// the removal, and the client then gets the fault first, which does no harm.
#define USBCDC_GONE_FAULT_DELAY_US (5000U * USEC_PER_MSEC)

// SET_ETHERNET_PACKET_FILTER and the frames this driver asks for: those to
// the adapter's own address and broadcasts (Linux: USB_CDC_PACKET_TYPE_DIRECTED
// and USB_CDC_PACKET_TYPE_BROADCAST in include/uapi/linux/usb/cdc.h).
#define USBCDC_SET_ETHERNET_PACKET_FILTER 0x43
#define USBCDC_PACKET_TYPE_DIRECTED       0x04
#define USBCDC_PACKET_TYPE_BROADCAST      0x08

/**
 * @brief How a result of the host controller driver is handled.
 */
enum __ResultKind {
    // The transfer ran and the device answered.
    __RESULT_DONE,
    // The device is gone. Every slot comes back like this after a pull.
    __RESULT_GONE,
    // The transfer failed on the bus, for example with a stall. The endpoint
    // is halted and the transfers behind this one wait.
    __RESULT_ENDPOINT_ERROR,
    // The request never reached the device: the controller driver refused
    // it, took it back, or the message could not be sent.
    __RESULT_REFUSED
};

static UsbCdcAdapter_t*
__Adapter(
    _In_ EthernetDevice_t* device)
{
    return device->Controller;
}

static usb_device_context_t*
__Context(
    _In_ UsbCdcAdapter_t* adapter)
{
    return &adapter->Device->DeviceContext;
}

static uuid_t
__Id(
    _In_ const UsbCdcAdapter_t* adapter)
{
    return adapter->Device->Base.Id;
}

static enum __ResultKind
__Classify(
    _In_ const struct ctt_usb_pipe_result* result)
{
    if (result->status == OS_ENOENT) {
        return __RESULT_GONE;
    }
    if (result->status != OS_EOK) {
        return __RESULT_REFUSED;
    }
    return result->result == CTT_USB_TRANSFER_STATUS_SUCCESS ? __RESULT_DONE : __RESULT_ENDPOINT_ERROR;
}

// Makes the worker run a pass soon, from code that holds the adapter lock.
static void
__WakeWorker(void)
{
    UsbCdcEventsLock();
    UsbCdcEventsWakeWorker();
    UsbCdcEventsUnlock();
}

// Tells the session that the adapter is gone, so the client stops and closes it,
// which closes the pipes.
static void
__SendGoneFault(
    _In_ UsbCdcAdapter_t* adapter)
{
    WARNING("USB CDC %u: the adapter was pulled or its controller stopped, it is out of use", __Id(adapter));
    adapter->GoneFault = USBCDC_GONE_FAULT_SENT;
    EthernetFault(&adapter->Ethernet, OS_ENOENT);
}

/**
 * @brief Takes a pulled adapter out of use. Nothing is submitted after this.
 * The link goes down with the next pass of the worker. The fault for the session
 * becomes due later, see UsbCdcGoneFault.
 */
static void
__SetGone(
    _In_ UsbCdcAdapter_t* adapter)
{
    if (adapter->State == USBCDC_GONE) {
        return;
    }

    DEBUG("USB CDC %u: the USB controller driver no longer has the adapter", __Id(adapter));
    adapter->State      = USBCDC_GONE;
    adapter->LinkReport = USBCDC_LINK_REPORT_DUE;
    if (usched_deadline_after_us(USBCDC_GONE_FAULT_DELAY_US, &adapter->GoneFaultTime) == 0) {
        adapter->GoneFault = USBCDC_GONE_FAULT_DUE;
    } else {
        // Without the clock the delay cannot be measured.
        __SendGoneFault(adapter);
    }
    __WakeWorker();
}

// Sends the fault of a pulled adapter once its time has come. The clock is only
// read while the fault is due.
static void
__CheckGoneFault(
    _In_ UsbCdcAdapter_t* adapter)
{
    struct timespec now;

    if (adapter->GoneFault != USBCDC_GONE_FAULT_DUE) {
        return;
    }

    // Without the clock the fault is sent at once.
    if (timespec_get(&now, TIME_MONOTONIC) == TIME_MONOTONIC &&
        (now.tv_sec < adapter->GoneFaultTime.tv_sec ||
         (now.tv_sec == adapter->GoneFaultTime.tv_sec && now.tv_nsec < adapter->GoneFaultTime.tv_nsec))) {
        return;
    }
    __SendGoneFault(adapter);
}

// Moves receive slots from the waiting list into the batch while the pipe
// has room. The caller sends the batch.
static void
__FillReceive(
    _In_ UsbCdcAdapter_t* adapter)
{
    struct ctt_usb_pipe_request request;
    EthernetSlot_t*             packet;
    oserr_t                     status;

    while (UsbCdcPipeHasRoom(&adapter->Receive)) {
        packet = UsbCdcPipeNextWaiting(&adapter->Receive);
        if (packet == NULL) {
            break;
        }

        adapter->Framing->SubmitRx(packet, &request);
        status = UsbCdcPipeBatch(&adapter->Receive, packet, &request);
        if (status != OS_EOK) {
            // The pipe had room, so this is a slot the pipe does not know.
            // It goes back to waiting and is cancelled by the next stop.
            WARNING_ONCE(usbcdc_receive_batch,
                "USB CDC %u: receive slot %u could not be queued: %u", __Id(adapter), request.slot, status);
            UsbCdcPipeWait(&adapter->Receive, request.slot, packet);
            break;
        }
    }
}

// Handles one finished receive transfer.
static void
__FinishReceive(
    _In_ UsbCdcAdapter_t*                  adapter,
    _In_ EthernetSlot_t*                   packet,
    _In_ const struct ctt_usb_pipe_result* result)
{
    uint32_t frameLength;

    switch (adapter->Framing->CompleteRx(result->length, &frameLength)) {
        case USBCDC_RECEIVE_FRAME:
            EthernetComplete(&adapter->Ethernet, packet, OS_EOK, frameLength);
            return;
        case USBCDC_RECEIVE_ERROR:
            EthernetReportReceiveDrop(&adapter->Ethernet, EthernetReceiveError);
            break;
        case USBCDC_RECEIVE_NOTHING:
            break;
    }

    // The slot holds no frame for the client and is used for the next one.
    UsbCdcPipeWait(&adapter->Receive, result->slot, packet);
}

/**
 * @brief Handles every result of one pipe that has arrived.
 *
 * A receive slot without a frame stays with the driver and waits for its
 * next transfer. A transmit slot always goes back to the client, with the
 * error when its frame was not sent.
 */
static void
__HandleResults(
    _In_ UsbCdcAdapter_t* adapter,
    _In_ UsbCdcPipe_t*    pipe)
{
    struct ctt_usb_pipe_result result;
    EthernetSlot_t*            packet;
    uint16_t                   slotIndices[ETHERNET_SLOTS];
    uint32_t                   count;
    bool                       isReceive = pipe == &adapter->Receive;
    bool                       gone = false;

    count = UsbCdcPipeTakeResults(pipe, &slotIndices[0], ETHERNET_SLOTS);
    for (uint32_t i = 0; i < count; i++) {
        packet = UsbCdcPipeFinish(pipe, slotIndices[i], &result);
        result.slot = slotIndices[i];

        switch (__Classify(&result)) {
            case __RESULT_DONE:
                pipe->FailureStreak = 0;
                if (isReceive) {
                    __FinishReceive(adapter, packet, &result);
                } else {
                    EthernetComplete(&adapter->Ethernet, packet, OS_EOK, adapter->Framing->CompleteTx(packet));
                }
                continue;
            case __RESULT_GONE:
                gone = true;
                break;
            case __RESULT_ENDPOINT_ERROR:
                pipe->Health = USBCDC_PIPE_FAILED;
                pipe->FailureStreak++;
                break;
            case __RESULT_REFUSED:
                pipe->FailureStreak++;
                break;
        }

        if (isReceive) {
            UsbCdcPipeWait(pipe, result.slot, packet);
        } else {
            EthernetComplete(&adapter->Ethernet, packet,
                result.status != OS_EOK ? result.status : OS_EDEVFAULT, 0);
        }
    }

    if (gone) {
        __SetGone(adapter);
        return;
    }
    if (pipe->FailureStreak >= USBCDC_FAILURE_LIMIT) {
        ERROR("USB CDC %u: %u transfers in a row failed on the bulk %s endpoint, the session is stopped",
              __Id(adapter), pipe->FailureStreak, isReceive ? "IN" : "OUT");
        EthernetFault(&adapter->Ethernet, OS_EDEVFAULT);
    }
}

/**
 * @brief Gets a pipe going again after a transfer failed on the bus.
 *
 * The controller halts the endpoint at such an error, and the transfers
 * behind the failed one wait. The driver takes all of them back, clears the
 * halt on the device, which also resets its data toggle, and resets the
 * endpoint at the controller, which resets the toggle there. Receive slots
 * are then submitted again. Transmit slots go back to the client with an
 * error, as their frames may or may not have left.
 *
 * A step that fails stops the session with a fault. OS_ENOENT means that the
 * controller driver no longer has the device, so the adapter was pulled.
 */
static void
__RecoverPipe(
    _In_ UsbCdcAdapter_t* adapter,
    _In_ UsbCdcPipe_t*    pipe)
{
    enum USBTransferCode code;
    EthernetSlot_t*      packet;
    bool                 isReceive = pipe == &adapter->Receive;
    oserr_t              status;

    if (pipe->Health != USBCDC_PIPE_FAILED) {
        return;
    }

    status = UsbCdcPipeFlush(pipe);
    if (status == OS_ENOENT) {
        __SetGone(adapter);
        return;
    }
    if (status != OS_EOK) {
        ERROR("USB CDC %u: taking the transfers of the bulk %s endpoint back after an error failed: %u",
              __Id(adapter), isReceive ? "IN" : "OUT", status);
        EthernetFault(&adapter->Ethernet, status);
        return;
    }

    if (!isReceive) {
        while ((packet = UsbCdcPipeNextWaiting(pipe)) != NULL) {
            EthernetComplete(&adapter->Ethernet, packet, OS_EDEVFAULT, 0);
        }
    }

    code = UsbClearFeature(__Context(adapter), USBPACKET_DIRECTION_ENDPOINT, pipe->Endpoint.Address,
        USB_FEATURE_HALT);
    if (code != USBTRANSFERCODE_SUCCESS) {
        ERROR("USB CDC %u: clearing the halt of the bulk %s endpoint failed with code %u",
              __Id(adapter), isReceive ? "IN" : "OUT", code);
        EthernetFault(&adapter->Ethernet, OS_EDEVFAULT);
        return;
    }

    status = UsbEndpointReset(__Context(adapter), pipe->Endpoint.Address);
    if (status == OS_ENOENT) {
        __SetGone(adapter);
        return;
    }
    if (status != OS_EOK) {
        ERROR("USB CDC %u: resetting the bulk %s endpoint failed: %u",
              __Id(adapter), isReceive ? "IN" : "OUT", status);
        EthernetFault(&adapter->Ethernet, status);
        return;
    }

    pipe->Health = USBCDC_PIPE_HEALTHY;
    if (!(pipe->Reports & USBCDC_PIPE_REPORT_RESET)) {
        pipe->Reports |= USBCDC_PIPE_REPORT_RESET;
        WARNING("USB CDC %u: a transfer on the bulk %s endpoint failed, the endpoint was reset. "
                "Later resets are not logged", __Id(adapter), isReceive ? "IN" : "OUT");
    }
}

// Selects a setting of the data interface on the device.
static oserr_t
__SelectDataSetting(
    _In_ UsbCdcAdapter_t* adapter,
    _In_ uint8_t          setting)
{
    enum USBTransferCode code;

    code = UsbSetInterface(__Context(adapter), adapter->Description.DataInterface, setting);
    if (code != USBTRANSFERCODE_SUCCESS) {
        ERROR("USB CDC %u: selecting setting %u of data interface %u failed with code %u",
              __Id(adapter), setting, adapter->Description.DataInterface, code);
        return OS_EDEVFAULT;
    }
    return OS_EOK;
}

// Opens the pipe of one direction on the client's pool of that direction.
static oserr_t
__OpenPipe(
    _In_ UsbCdcAdapter_t* adapter,
    _In_ UsbCdcPipe_t*    pipe)
{
    struct EthernetPoolMemory memory;
    bool                      isReceive = pipe == &adapter->Receive;
    uint32_t                  inFlightMax = USBCDC_IN_FLIGHT_MAX;
    oserr_t                   status;

    status = EthernetPoolMemory(&adapter->Ethernet, isReceive, &memory);
    if (status != OS_EOK) {
        ERROR("USB CDC %u: the session has no %s pool: %u", __Id(adapter), isReceive ? "receive" : "transmit", status);
        return status;
    }

    if (isReceive && __Context(adapter)->speed <= USBSPEED_FULL) {
        inFlightMax = USBCDC_IN_FLIGHT_FULL_SPEED_MAX;
    }

    status = UsbCdcPipeOpen(pipe, __Context(adapter), &memory, inFlightMax);
    if (status == OS_ENOENT) {
        // The controller driver refuses a pipe for a device it no longer has.
        __SetGone(adapter);
    } else if (status == OS_ENOTSUPPORTED) {
        ERROR("USB CDC %u: the USB controller of this adapter has no pipes, which only xHCI controllers have. "
              "The adapter cannot run there", __Id(adapter));
    } else if (status != OS_EOK) {
        ERROR("USB CDC %u: opening the pipe of the bulk %s endpoint failed: %u",
              __Id(adapter), isReceive ? "IN" : "OUT", status);
    }
    return status;
}

static oserr_t
__Prepare(
    _In_ EthernetDevice_t* device)
{
    UsbCdcAdapter_t* adapter = __Adapter(device);
    oserr_t          status;

    if (adapter->State == USBCDC_GONE) {
        return OS_ENOENT;
    }
    if (adapter->State != USBCDC_CREATED) {
        return OS_EBUSY;
    }

    if (adapter->DataInterface == USBCDC_DATA_IDLE) {
        status = __SelectDataSetting(adapter, adapter->Description.DataSetting);
        if (status != OS_EOK) {
            return status;
        }
        adapter->DataInterface = USBCDC_DATA_SELECTED;
    }

    // A pipe that is open when the other one fails is closed by the stop
    // that follows every failed prepare.
    status = __OpenPipe(adapter, &adapter->Receive);
    if (status != OS_EOK) {
        return status;
    }
    status = __OpenPipe(adapter, &adapter->Transmit);
    if (status != OS_EOK) {
        return status;
    }

    adapter->State = USBCDC_PREPARED;
    return OS_EOK;
}

// Asks the adapter for frames to its own address and for broadcasts. The
// request is optional in ECM, and an adapter without it passes those frames
// anyway, so a failure is only traced.
static void
__SetPacketFilter(
    _In_ UsbCdcAdapter_t* adapter)
{
    uint16_t             filter = USBCDC_PACKET_TYPE_DIRECTED | USBCDC_PACKET_TYPE_BROADCAST;
    enum USBTransferCode code;

    code = UsbExecutePacket(
        __Context(adapter),
        USBPACKET_DIRECTION_OUT | USBPACKET_DIRECTION_CLASS | USBPACKET_DIRECTION_INTERFACE,
        USBCDC_SET_ETHERNET_PACKET_FILTER,
        (uint8_t)(filter & 0xFF),
        (uint8_t)(filter >> 8),
        adapter->Description.ControlInterface,
        0,
        NULL
    );
    if (code != USBTRANSFERCODE_SUCCESS) {
        TRACE("USB CDC %u: the adapter did not take the packet filter (code %u)", __Id(adapter), code);
    }
}

static oserr_t
__Start(
    _In_ EthernetDevice_t* device)
{
    UsbCdcAdapter_t* adapter = __Adapter(device);

    if (adapter->State == USBCDC_GONE) {
        return OS_ENOENT;
    }
    if (adapter->State != USBCDC_PREPARED) {
        return OS_EBUSY;
    }

    __SetPacketFilter(adapter);
    adapter->State = USBCDC_RUNNING;

    // The receive slots the client posted since the prepare go out now.
    __FillReceive(adapter);
    UsbCdcPipeSend(&adapter->Receive);
    return OS_EOK;
}

// Flushes and closes one pipe. A failure is logged once per kind of pipe, as
// the teardown of the module tries again every second.
static oserr_t
__ClosePipe(
    _In_ UsbCdcAdapter_t* adapter,
    _In_ UsbCdcPipe_t*    pipe)
{
    oserr_t status;

    status = UsbCdcPipeClose(pipe);
    if (status != OS_EOK) {
        WARNING_ONCE(usbcdc_pipe_close,
            "USB CDC %u: the pipe of the bulk %s endpoint could not be closed (%u), "
            "the USB controller driver may still use the packet memory",
            __Id(adapter), pipe == &adapter->Receive ? "IN" : "OUT", status);
    }
    return status;
}

/**
 * OS_EOK from both closes proves that the controller and its driver no
 * longer touch the client's memory: every slot was taken back and every
 * mapping of the pools is gone. The shared code then gives the slots back to
 * the client as cancelled. After an error nothing was given up, and the next
 * call carries on where this one stopped.
 */
static oserr_t
__Stop(
    _In_ EthernetDevice_t* device)
{
    UsbCdcAdapter_t* adapter = __Adapter(device);
    oserr_t          status;

    if (adapter->State != USBCDC_GONE) {
        adapter->State = USBCDC_STOPPING;
    }

    status = __ClosePipe(adapter, &adapter->Receive);
    if (status != OS_EOK) {
        return status;
    }
    status = __ClosePipe(adapter, &adapter->Transmit);
    if (status != OS_EOK) {
        return status;
    }

    if (adapter->State != USBCDC_GONE) {
        adapter->State = USBCDC_CREATED;
    }
    return OS_EOK;
}

static oserr_t
__SubmitReceive(
    _In_ UsbCdcAdapter_t* adapter,
    _In_ EthernetSlot_t*  packet)
{
    uint32_t slotIndex;
    uint32_t offset;

    if (adapter->State != USBCDC_PREPARED && adapter->State != USBCDC_RUNNING) {
        return OS_EBUSY;
    }

    // Every receive slot waits first, so the slots go to the controller in
    // the order the client posted them. Before the start they stay there.
    EthernetPacketPosition(packet, &slotIndex, &offset);
    UsbCdcPipeWait(&adapter->Receive, slotIndex, packet);
    if (adapter->State == USBCDC_RUNNING) {
        __FillReceive(adapter);
    }
    return OS_EOK;
}

static oserr_t
__SubmitTransmit(
    _In_ UsbCdcAdapter_t* adapter,
    _In_ EthernetSlot_t*  packet)
{
    struct ctt_usb_pipe_request request;
    oserr_t                     status;

    // OS_EBUSY tells the client that the queue is full. It tries again when
    // earlier frames have left.
    if (adapter->State != USBCDC_RUNNING || !UsbCdcPipeHasRoom(&adapter->Transmit)) {
        return OS_EBUSY;
    }

    status = adapter->Framing->SubmitTx(packet, adapter->Transmit.Endpoint.MaxPacketSize, &request);
    if (status != OS_EOK) {
        return status;
    }
    return UsbCdcPipeBatch(&adapter->Transmit, packet, &request);
}

static oserr_t
__Submit(
    _In_ EthernetDevice_t* device,
    _In_ EthernetSlot_t*   slot)
{
    UsbCdcAdapter_t* adapter = __Adapter(device);

    if (adapter->State == USBCDC_GONE) {
        return OS_ENOENT;
    }
    if (EthernetPacketIsReceive(slot)) {
        return __SubmitReceive(adapter, slot);
    }
    return __SubmitTransmit(adapter, slot);
}

// The client's batch is complete. Its requests leave in one message per pipe.
static void
__BatchEnd(
    _In_ EthernetDevice_t* device)
{
    UsbCdcAdapter_t* adapter = __Adapter(device);

    if (adapter->State != USBCDC_RUNNING) {
        return;
    }
    UsbCdcPipeSend(&adapter->Receive);
    UsbCdcPipeSend(&adapter->Transmit);
}

static oserr_t
__ReadLink(
    _In_  EthernetDevice_t* device,
    _Out_ struct PhyLink*   link)
{
    UsbCdcAdapter_t* adapter = __Adapter(device);

    // Makes no request to the device: the state comes from the reports of
    // the interrupt endpoint.
    (void)UsbCdcNotifyRead(&adapter->Notify, link);
    if (adapter->State == USBCDC_GONE) {
        link->Carrier = 0;
        link->Speed   = 0;
    }
    return OS_EOK;
}

static void
__Poll(
    _In_ EthernetDevice_t* device)
{
    UsbCdcAdapter_t* adapter = __Adapter(device);

    __HandleResults(adapter, &adapter->Transmit);
    __HandleResults(adapter, &adapter->Receive);
    if (adapter->State != USBCDC_RUNNING) {
        return;
    }

    // A recovery can find out that the adapter was pulled.
    __RecoverPipe(adapter, &adapter->Transmit);
    __RecoverPipe(adapter, &adapter->Receive);
    if (adapter->State != USBCDC_RUNNING) {
        return;
    }

    // Receive slots that came back without a frame, or that waited for
    // room, go out again in one message.
    __FillReceive(adapter);
    UsbCdcPipeSend(&adapter->Receive);
}

static const struct EthernetOperations g_operations = {
    .Prepare = __Prepare,
    .Start = __Start,
    .Stop = __Stop,
    .Submit = __Submit,
    .ReadLink = __ReadLink,
    .Poll = __Poll,
    .BatchEnd = __BatchEnd
};

// Reads the MAC address from the string the Ethernet descriptor names.
static oserr_t
__ReadMac(
    _In_ UsbCdcAdapter_t* adapter)
{
    enum USBTransferCode code;
    mstring_t*           string = NULL;
    char*                text;
    oserr_t              status;

    code = UsbGetStringDescriptor(__Context(adapter), USB_LANGUAGE_ENGLISH,
        adapter->Description.MacString, &string);
    if (code != USBTRANSFERCODE_SUCCESS) {
        ERROR("USB CDC %u: reading the MAC string (index %u) failed with code %u",
              __Id(adapter), adapter->Description.MacString, code);
        return OS_EDEVFAULT;
    }

    text = mstr_u8(string);
    mstr_delete(string);
    if (text == NULL) {
        ERROR("USB CDC %u: no memory for the MAC string", __Id(adapter));
        return OS_EOOM;
    }

    status = UsbCdcDescriptorsParseMac(text, &adapter->Mac[0]);
    if (status != OS_EOK) {
        ERROR("USB CDC %u: the MAC string \"%s\" is not a usable address (12 hex digits, not zero, "
              "not a group address)", __Id(adapter), text);
    }
    free(text);
    return status;
}

// Reads the selected configuration and finds the Ethernet function in it.
static oserr_t
__ReadDescription(
    _In_ UsbCdcAdapter_t* adapter)
{
    enum UsbCdcDescriptorResult result;
    enum USBTransferCode        code;
    uint8_t*                    bytes = NULL;
    uint16_t                    length = 0;

    code = UsbGetConfigDescriptorBytes(__Context(adapter), __Context(adapter)->configuration_index,
        &bytes, &length);
    if (code != USBTRANSFERCODE_SUCCESS) {
        ERROR("USB CDC %u: reading configuration %u failed with code %u",
              __Id(adapter), __Context(adapter)->configuration_index, code);
        return OS_EDEVFAULT;
    }

    result = UsbCdcDescriptorsParse(bytes, length, &adapter->Description);
    free(bytes);
    if (result != USBCDC_DESCRIPTORS_OK) {
        // Every CDC device is offered to this driver, also a serial adapter.
        NOTICE("USB CDC %u: usb %04x:%04x is not driven, %s", __Id(adapter),
               adapter->Device->Base.VendorId, adapter->Device->Base.ProductId,
               UsbCdcDescriptorsResultText(result));
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

oserr_t
UsbCdcAdapterCreate(
    _In_  UsbDevice_t*      device,
    _Out_ UsbCdcAdapter_t** adapterOut)
{
    struct EthernetRegistrationConfig config = {
        .MinRxSlots = USBCDC_MIN_RX_SLOTS,
        .BufferAlignment = USBCDC_BUFFER_ALIGNMENT
    };
    UsbCdcAdapter_t* adapter;
    oserr_t          status;

    *adapterOut = NULL;

    adapter = calloc(1, sizeof(UsbCdcAdapter_t));
    if (adapter == NULL) {
        ERROR("USB CDC %u: no memory for the adapter", device->Base.Id);
        return OS_EOOM;
    }
    ELEMENT_INIT(&adapter->Header, (uintptr_t)device->Base.Id, adapter);
    adapter->Device  = device;
    adapter->Framing = &g_usbCdcEcmFraming;
    adapter->Ethernet.Operations = &g_operations;
    adapter->Ethernet.Controller = adapter;
    adapter->Notify.TransferId   = UUID_INVALID;

    status = __ReadDescription(adapter);
    if (status != OS_EOK) {
        goto failed;
    }
    adapter->Receive.Endpoint  = adapter->Description.BulkIn;
    adapter->Transmit.Endpoint = adapter->Description.BulkOut;

    status = __ReadMac(adapter);
    if (status != OS_EOK) {
        goto failed;
    }

    // Setting 0 of the data interface has no endpoints and puts the adapter
    // in its reset state. An adapter whose only setting has the endpoints
    // needs no selection.
    if (adapter->Description.DataSetting == 0) {
        adapter->DataInterface = USBCDC_DATA_SELECTED;
    } else {
        status = __SelectDataSetting(adapter, 0);
        if (status != OS_EOK) {
            goto failed;
        }
    }

    config.Tailroom = adapter->Framing->Tailroom;
    status = EthernetRegister(&adapter->Ethernet, device->Base.Id, &adapter->Mac[0], &config);
    if (status != OS_EOK) {
        ERROR("USB CDC %u: registering the adapter failed: %u", device->Base.Id, status);
        goto failed;
    }

    DEBUG("USB CDC %u: usb %04x:%04x %s adapter %02x:%02x:%02x:%02x:%02x:%02x, "
          "bulk IN %02x and OUT %02x with %u-byte packets",
          device->Base.Id, device->Base.VendorId, device->Base.ProductId, adapter->Framing->Name,
          adapter->Mac[0], adapter->Mac[1], adapter->Mac[2], adapter->Mac[3], adapter->Mac[4], adapter->Mac[5],
          adapter->Description.BulkIn.Address, adapter->Description.BulkOut.Address,
          adapter->Description.BulkIn.MaxPacketSize);
    *adapterOut = adapter;
    return OS_EOK;

failed:
    free(adapter);
    return status;
}

oserr_t
UsbCdcAdapterStart(
    _In_ UsbCdcAdapter_t* adapter)
{
    return UsbCdcNotifyStart(&adapter->Notify, __Context(adapter), &adapter->Description.Interrupt);
}

// Lets go of one pipe of a pulled adapter. A completed detach proves that the
// controller driver has unmapped it, also when the flush fails or when the pipe
// was opened without an answer. Without that proof nothing is asked: a flush
// could wait for slots that never come back, and the controller driver keeps its
// own view of the packet memory in any case.
static void
__AbandonPipe(
    _In_ UsbCdcAdapter_t*        adapter,
    _In_ UsbCdcPipe_t*           pipe,
    _In_ enum DeviceRemoveReason reason)
{
    oserr_t status;

    if (reason == DeviceRemoveGone && pipe->State == USBCDC_PIPE_OPEN) {
        status = UsbCdcPipeClose(pipe);
        if (status != OS_EOK) {
            WARNING("USB CDC %u: the pipe of the bulk %s endpoint of the pulled adapter could not be ended (%u), "
                    "the USB controller driver keeps its record",
                    __Id(adapter), pipe == &adapter->Receive ? "IN" : "OUT", status);
        }
    }
    UsbCdcPipeForget(pipe);
}

oserr_t
UsbCdcAdapterDestroy(
    _In_ UsbCdcAdapter_t*        adapter,
    _In_ enum DeviceRemoveReason reason)
{
    oserr_t status;

    // A pulled adapter lets go of everything on the USB side first. The stop
    // that EthernetCleanup asks for finds both pipes closed then. The device
    // manager tells the client of the removal, but only when the bus has proven
    // that it let go. Otherwise the client needs the fault.
    if (reason != DeviceRemoveLeaving) {
        adapter->State = USBCDC_GONE;
        if (reason == DeviceRemoveGone) {
            adapter->GoneFault = USBCDC_GONE_FAULT_NOT_DUE;
        } else if (adapter->GoneFault != USBCDC_GONE_FAULT_SENT) {
            __SendGoneFault(adapter);
        }
        __AbandonPipe(adapter, &adapter->Receive, reason);
        __AbandonPipe(adapter, &adapter->Transmit, reason);
        UsbCdcNotifyStop(&adapter->Notify, __Context(adapter), reason);
    }

    // Stops a prepared or running adapter first, which closes the pipes.
    // Until that has worked the client's pools stay attached.
    status = EthernetCleanup(&adapter->Ethernet);
    if (status != OS_EOK) {
        return status;
    }

    UsbCdcNotifyStop(&adapter->Notify, __Context(adapter), reason);
    return OS_EOK;
}

// Tells the client the link state when it changed since the last report.
static void
__ReportLink(
    _In_ UsbCdcAdapter_t* adapter)
{
    struct PhyLink link;
    uint32_t       changes;
    oserr_t        status;

    changes = UsbCdcNotifyRead(&adapter->Notify, &link);
    if (adapter->LinkReport == USBCDC_LINK_REPORT_DONE && changes == adapter->LinkChangesReported) {
        return;
    }

    // The shared code reads the link through __ReadLink and sends the event.
    // On an error it keeps the old state, and the next pass tries again.
    status = EthernetReadConfiguration(&adapter->Ethernet);
    if (status != OS_EOK) {
        return;
    }
    adapter->LinkReport          = USBCDC_LINK_REPORT_DONE;
    adapter->LinkChangesReported = changes;

    // An adapter that never told its bit rate reports speed 0.
    if (!link.Carrier || adapter->State == USBCDC_GONE) {
        DEBUG("USB CDC %u: link down", __Id(adapter));
    } else if (link.Speed != 0) {
        DEBUG("USB CDC %u: link up, %u Mbit/s", __Id(adapter), link.Speed);
    } else {
        DEBUG("USB CDC %u: link up", __Id(adapter));
    }
}

void
UsbCdcAdapterProcess(
    _In_ UsbCdcAdapter_t* adapter)
{
    // EthernetPoll calls __Poll while the session has queues and no fault,
    // and pushes what was completed to the client.
    EthernetPoll(&adapter->Ethernet);

    if (adapter->State != USBCDC_GONE) {
        UsbCdcNotifyRecover(&adapter->Notify, __Context(adapter), &adapter->Description.Interrupt);
    }
    __ReportLink(adapter);
    __CheckGoneFault(adapter);
}

bool
UsbCdcAdapterStoreResults(
    _In_ UsbCdcAdapter_t*                  adapter,
    _In_ uint32_t                          pipeId,
    _In_ uint32_t                          round,
    _In_ const struct ctt_usb_pipe_result* results,
    _In_ uint32_t                          count)
{
    // The ID of a pipe is unique in the controller driver, and a closed pipe
    // has ID 0, which no open pipe has.
    if (adapter->Receive.State == USBCDC_PIPE_OPEN && adapter->Receive.Pipe.ID == pipeId) {
        return UsbCdcPipeStoreResults(&adapter->Receive, round, results, count);
    }
    if (adapter->Transmit.State == USBCDC_PIPE_OPEN && adapter->Transmit.Pipe.ID == pipeId) {
        return UsbCdcPipeStoreResults(&adapter->Transmit, round, results, count);
    }
    return false;
}

bool
UsbCdcAdapterStoreTransfer(
    _In_ UsbCdcAdapter_t*     adapter,
    _In_ uuid_t               transferId,
    _In_ enum USBTransferCode transferStatus,
    _In_ size_t               dataIndex)
{
    if (adapter->Notify.TransferId != transferId) {
        return false;
    }
    return UsbCdcNotifyHandle(&adapter->Notify, transferStatus, dataIndex);
}
