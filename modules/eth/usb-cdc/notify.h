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
 * The interrupt endpoint of the control interface. The adapter reports link
 * changes on it as CDC notifications: whether a cable is connected, and the
 * bit rates of the link.
 *
 * The driver keeps one periodic transfer queued on the endpoint. Each packet
 * arrives as a transfer_status event on the event loop job, which stores the
 * link state under the events lock and wakes the worker when it changed.
 * UsbCdcNotifyRead returns the stored state and makes no request.
 *
 * An adapter without the endpoint counts as connected.
 */

#ifndef __USB_CDC_NOTIFY_H__
#define __USB_CDC_NOTIFY_H__

#include <ddk/devices/device.h>
#include <usb/usb.h>

#include <ddk/eth/netadapter.h>
#include "descriptors.h"

// bmRequestType of every notification: from the device, class, interface.
#define USBCDC_NOTIFICATION_TYPE         0xA1
// bNotificationType values (Linux: USB_CDC_NOTIFY_NETWORK_CONNECTION and
// USB_CDC_NOTIFY_SPEED_CHANGE in include/uapi/linux/usb/cdc.h).
#define USBCDC_NOTIFY_NETWORK_CONNECTION 0x00
#define USBCDC_NOTIFY_SPEED_CHANGE       0x2A
// A notification starts with these 8 bytes. A speed change has 8 more.
#define USBCDC_NOTIFICATION_HEADER_SIZE  8U
#define USBCDC_NOTIFICATION_SPEED_SIZE   16U

/**
 * @brief What one notification says.
 */
enum UsbCdcNotificationKind {
    // Not a notification this driver reads, or too short.
    USBCDC_NOTIFICATION_OTHER,
    // The cable was connected or pulled. See UsbCdcNotification.Connected.
    USBCDC_NOTIFICATION_CONNECTION,
    // The bit rates of the link. See UsbCdcNotification.BitRate.
    USBCDC_NOTIFICATION_SPEED
};

struct UsbCdcNotification {
    enum UsbCdcNotificationKind Kind;
    bool                        Connected;
    // Bits per second from the adapter to the host, the first of the two
    // rates a speed change carries (struct usb_cdc_speed_change in Linux).
    uint32_t                    BitRate;
};

/**
 * @brief State of the periodic transfer on the interrupt endpoint.
 */
enum UsbCdcNotifyState {
    // The adapter has no interrupt endpoint. The link counts as up.
    USBCDC_NOTIFY_ABSENT,
    // The transfer is not queued.
    USBCDC_NOTIFY_STOPPED,
    // The transfer is queued and reports arrive.
    USBCDC_NOTIFY_RUNNING,
    // The endpoint answered with a stall. UsbCdcNotifyRecover restarts it.
    USBCDC_NOTIFY_STALLED,
    // The halt is being cleared and the transfer restarted. Reports are read
    // already, as the controller driver can queue the transfer again before
    // the last step has answered.
    USBCDC_NOTIFY_RECOVERING
};

typedef struct UsbCdcNotify {
    // Set by UsbCdcNotifyStart and unchanged until UsbCdcNotifyStop.
    USBTransfer_t          Transfer;
    uint8_t*               Buffer;
    size_t                 TransferLength;
    size_t                 PacketSize;

    // The fields below are shared with the event loop job and protected by
    // the events lock.
    enum UsbCdcNotifyState State;
    uuid_t                 TransferId;
    bool                   Connected;
    uint32_t               BitRate;
    // Raised with every change of Connected or BitRate.
    uint32_t               Changes;
    // Transfers that ended with an error.
    uint32_t               FailedTransfers;
} UsbCdcNotify_t;

/**
 * @brief Reads one notification.
 * @param bytes The bytes of one packet from the interrupt endpoint.
 * @param length Number of bytes that may be read.
 * @param notification Receives what the packet says.
 */
__EXTERN void
UsbCdcNotificationParse(
    _In_  const uint8_t*             bytes,
    _In_  size_t                     length,
    _Out_ struct UsbCdcNotification* notification);

/**
 * @brief Queues the periodic transfer. The caller holds the adapter lock.
 * @param notify Zeroed state.
 * @param endpoint The interrupt endpoint. Without one (Address 0) nothing is
 *                 queued and the link counts as up.
 * @return OS_EOK, or the error of the buffer or of the transfer. Nothing is
 *         left behind then.
 */
__EXTERN oserr_t
UsbCdcNotifyStart(
    _In_ UsbCdcNotify_t*              notify,
    _In_ usb_device_context_t*        deviceContext,
    _In_ const struct UsbCdcEndpoint* endpoint);

/**
 * @brief Ends the link reports. The caller holds the adapter lock. Safe for
 * state that was never started or is stopped already.
 *
 * What happens to the transfer and its buffer depends on the reason:
 * DeviceRemoveGone:              the controller has ended the transfer. Nothing
 *                                is sent, and the buffer is freed.
 * DeviceRemoveGoneBusNotStopped: nothing is sent, and the buffer is never freed,
 *                                as the controller may still write it.
 * DeviceRemoveLeaving:           the transfer is taken back from the
 *                                controller, then the buffer is freed.
 */
__EXTERN void
UsbCdcNotifyStop(
    _In_ UsbCdcNotify_t*         notify,
    _In_ usb_device_context_t*   deviceContext,
    _In_ enum DeviceRemoveReason reason);

/**
 * @brief Restarts the endpoint after a stall: clears the halt on the device,
 * resets the endpoint at the controller and starts the transfer again. Does
 * nothing when the endpoint is not stalled. After a step that failed, or a new
 * stall during the steps, the state is USBCDC_NOTIFY_STALLED and the next call
 * tries again. The caller holds the adapter lock.
 */
__EXTERN void
UsbCdcNotifyRecover(
    _In_ UsbCdcNotify_t*              notify,
    _In_ usb_device_context_t*        deviceContext,
    _In_ const struct UsbCdcEndpoint* endpoint);

/**
 * @brief Stores what a transfer_status event of this transfer brought.
 * Called on the event loop job with the events lock held. Makes no request.
 * @param transferStatus How the transfer of the packet ended.
 * @param dataIndex Offset of the packet in the buffer of the transfer.
 * @return true when the worker has something to do: the link changed or the
 *         endpoint stalled.
 */
__EXTERN bool
UsbCdcNotifyHandle(
    _In_ UsbCdcNotify_t*      notify,
    _In_ enum USBTransferCode transferStatus,
    _In_ size_t               dataIndex);

/**
 * @brief Reads the stored link state. Takes the events lock for a moment.
 * @param link Receives carrier, speed in Mbit/s (0 when the adapter never
 *             told) and full duplex.
 * @return The number of changes so far, to tell a new state from the one
 *         that was reported last.
 */
__EXTERN uint32_t
UsbCdcNotifyRead(
    _In_  UsbCdcNotify_t* notify,
    _Out_ struct PhyLink* link);

#endif //!__USB_CDC_NOTIFY_H__
