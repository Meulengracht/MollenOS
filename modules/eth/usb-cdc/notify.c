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
 * Link reports from the interrupt endpoint. See notify.h.
 */

#include <ctt_usbhost_service_client.h>
#include <ddk/bufferpool.h>
#include <ddk/utils.h>
#include <gracht/link/vali.h>
#include <internal/_utils.h>
#include <string.h>

#include "events.h"
#include "notify.h"

// Packets the buffer of the periodic transfer has room for. The controller
// driver fills one packet after the other and starts over at the end.
#define __NOTIFY_PACKETS 4U

void
UsbCdcNotificationParse(
    _In_  const uint8_t*             bytes,
    _In_  size_t                     length,
    _Out_ struct UsbCdcNotification* notification)
{
    uint16_t value;
    uint16_t dataLength;

    *notification = (struct UsbCdcNotification) { .Kind = USBCDC_NOTIFICATION_OTHER };
    if (length < USBCDC_NOTIFICATION_HEADER_SIZE || bytes[0] != USBCDC_NOTIFICATION_TYPE) {
        return;
    }

    // The header is laid out like a control request: type, code, wValue,
    // wIndex (the interface) and wLength (bytes of data that follow).
    value      = (uint16_t)(bytes[2] | ((uint16_t)bytes[3] << 8));
    dataLength = (uint16_t)(bytes[6] | ((uint16_t)bytes[7] << 8));
    if (bytes[1] == USBCDC_NOTIFY_NETWORK_CONNECTION) {
        notification->Kind      = USBCDC_NOTIFICATION_CONNECTION;
        notification->Connected = value != 0;
        return;
    }

    // An adapter with 8-byte packets sends the two rates in a packet of
    // their own. That packet has no header, so it is not read and the speed
    // stays unknown.
    if (bytes[1] == USBCDC_NOTIFY_SPEED_CHANGE && dataLength >= 8 &&
        length >= USBCDC_NOTIFICATION_SPEED_SIZE) {
        notification->Kind    = USBCDC_NOTIFICATION_SPEED;
        notification->BitRate = (uint32_t)bytes[8] | ((uint32_t)bytes[9] << 8) |
                                ((uint32_t)bytes[10] << 16) | ((uint32_t)bytes[11] << 24);
    }
}

// Stores what the packet at an offset of the buffer says. Returns true when
// the link state changed. The caller holds the events lock.
static bool
__StorePacket(
    _In_ UsbCdcNotify_t* notify,
    _In_ size_t          dataIndex)
{
    struct UsbCdcNotification notification;
    size_t                    length;

    // The controller driver names the packet by its offset in the buffer.
    if (dataIndex >= notify->TransferLength) {
        return false;
    }
    length = notify->TransferLength - dataIndex;
    if (length > notify->PacketSize) {
        length = notify->PacketSize;
    }

    UsbCdcNotificationParse(notify->Buffer + dataIndex, length, &notification);
    if (notification.Kind == USBCDC_NOTIFICATION_CONNECTION &&
        notification.Connected != notify->Connected) {
        notify->Connected = notification.Connected;
        notify->Changes++;
        return true;
    }
    if (notification.Kind == USBCDC_NOTIFICATION_SPEED && notification.BitRate != notify->BitRate) {
        notify->BitRate = notification.BitRate;
        notify->Changes++;
        return true;
    }
    return false;
}

oserr_t
UsbCdcNotifyStart(
    _In_ UsbCdcNotify_t*              notify,
    _In_ usb_device_context_t*        deviceContext,
    _In_ const struct UsbCdcEndpoint* endpoint)
{
    usb_endpoint_descriptor_t descriptor = {
        .Length = 7,
        .Type = USB_DESCRIPTOR_ENDPOINT,
        .Address = endpoint->Address,
        .Attributes = endpoint->Attributes,
        .MaxPacketSize = endpoint->PacketField,
        .Interval = endpoint->Interval
    };
    usb_endpoint_descriptor_t* described = &descriptor;
    struct vali_link_message   message = VALI_MSG_INIT_HANDLE(deviceContext->controller_driver_id);
    void*                      buffer;
    uuid_t                     transferId;
    oserr_t                    status;

    if (endpoint->Address == 0) {
        notify->State = USBCDC_NOTIFY_ABSENT;
        return OS_EOK;
    }

    // The reports come as events, and the controller driver can only send an
    // event to a program that has subscribed to its usbhost protocol. The
    // subscription is kept for as long as the module runs.
    if (ctt_usbhost_subscribe(GetGrachtClient(), &message.base) != 0) {
        ERROR("USB CDC: subscribing to the events of the USB controller driver failed");
        return OS_EUNKNOWN;
    }

    // One packet of a high-speed endpoint can carry up to three times its
    // packet size per interval. The transfer covers a whole number of them.
    notify->PacketSize     = (size_t)USB_ENDPOINT_MPS(described) * (USB_ENDPOINT_BANDWIDTH(described));
    notify->TransferLength = notify->PacketSize * __NOTIFY_PACKETS;

    status = BufferPoolAllocate(UsbRetrievePool(), notify->TransferLength, &buffer);
    if (status != OS_EOK) {
        ERROR("USB CDC: allocating %u bytes for the link reports failed: %u",
              (unsigned int)notify->TransferLength, status);
        return status;
    }
    memset(buffer, 0, notify->TransferLength);
    notify->Buffer = buffer;

    UsbTransferInitialize(
        &notify->Transfer,
        deviceContext,
        described,
        USBTRANSFER_TYPE_INTERRUPT,
        USBTRANSFER_DIRECTION_IN,
        0,
        BufferPoolHandle(UsbRetrievePool()),
        BufferPoolOffset(UsbRetrievePool(), buffer),
        notify->TransferLength
    );

    status = UsbTransferQueuePeriodic(deviceContext, &notify->Transfer, &transferId);
    if (status != OS_EOK) {
        ERROR("USB CDC: queueing the transfer for the link reports failed: %u", status);
        status = BufferPoolFree(UsbRetrievePool(), buffer);
        if (status != OS_EOK) {
            WARNING("USB CDC: freeing the buffer of the link reports failed: %u", status);
        }
        notify->Buffer = NULL;
        return OS_EDEVFAULT;
    }

    // The ID of the transfer is only known now, and a report can have
    // arrived before. Its event found no transfer with that ID and was
    // skipped, but its packet is in the buffer, which was zero before. An
    // adapter says only once that its cable is connected, so the packets
    // that are there already are read here, in the order they were filled.
    UsbCdcEventsLock();
    notify->TransferId = transferId;
    notify->State      = USBCDC_NOTIFY_RUNNING;
    for (size_t offset = 0; offset < notify->TransferLength; offset += notify->PacketSize) {
        if (__StorePacket(notify, offset)) {
            UsbCdcEventsWakeWorker();
        }
    }
    UsbCdcEventsUnlock();
    return OS_EOK;
}

// Ends the transfer with the given ID. Returns whether its buffer may be freed.
static bool
__EndTransfer(
    _In_ usb_device_context_t*   deviceContext,
    _In_ uuid_t                  transferId,
    _In_ enum DeviceRemoveReason reason)
{
    oserr_t status;

    switch (reason) {
        case DeviceRemoveGone:
            return true;
        case DeviceRemoveGoneBusNotStopped:
            DEBUG("USB CDC: the buffer of the link reports is kept, as the USB controller may still write it");
            return false;
        case DeviceRemoveLeaving:
            break;
    }

    status = UsbTransferDequeuePeriodic(deviceContext, transferId);
    if (status != OS_EOK) {
        // The controller may still write into the buffer, so it stays
        // allocated. That loses a few bytes and keeps other users of the pool
        // safe.
        WARNING("USB CDC: taking the transfer for the link reports back failed (%u), "
                "its buffer is not freed", status);
        return false;
    }
    return true;
}

void
UsbCdcNotifyStop(
    _In_ UsbCdcNotify_t*         notify,
    _In_ usb_device_context_t*   deviceContext,
    _In_ enum DeviceRemoveReason reason)
{
    uuid_t  transferId = UUID_INVALID;
    oserr_t status;

    // After this the event loop job no longer reads the buffer.
    UsbCdcEventsLock();
    if (notify->State == USBCDC_NOTIFY_RUNNING || notify->State == USBCDC_NOTIFY_STALLED ||
        notify->State == USBCDC_NOTIFY_RECOVERING) {
        transferId         = notify->TransferId;
        notify->TransferId = UUID_INVALID;
        notify->State      = USBCDC_NOTIFY_STOPPED;
    }
    UsbCdcEventsUnlock();

    if (transferId != UUID_INVALID && !__EndTransfer(deviceContext, transferId, reason)) {
        notify->Buffer = NULL;
        return;
    }

    if (notify->Buffer != NULL) {
        status = BufferPoolFree(UsbRetrievePool(), notify->Buffer);
        if (status != OS_EOK) {
            WARNING("USB CDC: freeing the buffer of the link reports failed: %u", status);
        }
        notify->Buffer = NULL;
    }
}

// Leaves USBCDC_NOTIFY_RECOVERING for the given state. Any other state was set
// while the steps ran, by a new stall for example, and is kept.
static void
__EndRecovery(
    _In_ UsbCdcNotify_t*        notify,
    _In_ enum UsbCdcNotifyState state)
{
    UsbCdcEventsLock();
    if (notify->State == USBCDC_NOTIFY_RECOVERING) {
        notify->State = state;
    }
    UsbCdcEventsUnlock();
}

void
UsbCdcNotifyRecover(
    _In_ UsbCdcNotify_t*              notify,
    _In_ usb_device_context_t*        deviceContext,
    _In_ const struct UsbCdcEndpoint* endpoint)
{
    enum USBTransferCode code;
    uuid_t               transferId;
    oserr_t              status;

    // The state changes before the first step. The transfer can run again
    // before the last step has answered, and its events must be read then.
    UsbCdcEventsLock();
    if (notify->State != USBCDC_NOTIFY_STALLED) {
        UsbCdcEventsUnlock();
        return;
    }
    notify->State = USBCDC_NOTIFY_RECOVERING;
    transferId    = notify->TransferId;
    UsbCdcEventsUnlock();

    // The halt is cleared on the device, then the endpoint is reset at the
    // controller, then the transfer runs again. When a step fails, the next
    // pass of the worker starts over with the first one.
    code = UsbClearFeature(deviceContext, USBPACKET_DIRECTION_ENDPOINT, endpoint->Address, USB_FEATURE_HALT);
    if (code != USBTRANSFERCODE_SUCCESS) {
        WARNING_ONCE(usbcdc_notify_halt,
            "USB CDC: clearing the halt of the interrupt endpoint failed with code %u", code);
        __EndRecovery(notify, USBCDC_NOTIFY_STALLED);
        return;
    }

    // OS_EINPROGRESS means that the endpoint is not halted at the controller and
    // the transfer is pending. That happens when an earlier reset worked but
    // its answer came after the time limit, so it is no failure.
    status = UsbEndpointReset(deviceContext, endpoint->Address);
    if (status != OS_EOK && status != OS_EINPROGRESS) {
        WARNING_ONCE(usbcdc_notify_reset,
            "USB CDC: resetting the interrupt endpoint failed: %u", status);
        __EndRecovery(notify, USBCDC_NOTIFY_STALLED);
        return;
    }

    // The xHCI driver queues the stalled transfer again by itself as part of
    // the endpoint reset, and then answers this request with OS_EBUSY. The
    // transfer is under way in that case, so it is no failure.
    status = UsbTransferResetPeriodic(deviceContext, transferId);
    if (status != OS_EOK && status != OS_EBUSY) {
        WARNING_ONCE(usbcdc_notify_restart,
            "USB CDC: restarting the transfer for the link reports failed: %u", status);
        __EndRecovery(notify, USBCDC_NOTIFY_STALLED);
        return;
    }
    __EndRecovery(notify, USBCDC_NOTIFY_RUNNING);
}

bool
UsbCdcNotifyHandle(
    _In_ UsbCdcNotify_t*      notify,
    _In_ enum USBTransferCode transferStatus,
    _In_ size_t               dataIndex)
{
    if (notify->State != USBCDC_NOTIFY_RUNNING && notify->State != USBCDC_NOTIFY_RECOVERING) {
        return false;
    }

    if (transferStatus != USBTRANSFERCODE_SUCCESS) {
        notify->FailedTransfers++;
        if (transferStatus == USBTRANSFERCODE_STALL) {
            notify->State = USBCDC_NOTIFY_STALLED;
            return true;
        }
        return false;
    }
    return __StorePacket(notify, dataIndex);
}

uint32_t
UsbCdcNotifyRead(
    _In_  UsbCdcNotify_t* notify,
    _Out_ struct PhyLink* link)
{
    uint32_t changes;
    uint32_t bitRate;
    bool     connected;

    UsbCdcEventsLock();
    connected = notify->State == USBCDC_NOTIFY_ABSENT || notify->Connected;
    bitRate   = notify->BitRate;
    changes   = notify->Changes;
    UsbCdcEventsUnlock();

    // The link layer counts in Mbit/s. A USB adapter does not report duplex,
    // and every adapter of this kind is a switch port with full duplex.
    link->Carrier    = connected ? 1 : 0;
    link->FullDuplex = 1;
    link->Speed      = connected ? bitRate / 1000000U : 0;
    return changes;
}
