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
 * Driver for USB CDC Ethernet adapters. One adapter is a USB device with a
 * control interface (link reports), a data interface (a bulk IN and a bulk
 * OUT endpoint) and a MAC address in a string. This file holds the state of
 * one adapter and ties the parts of the driver together:
 *
 * - descriptors.h  Reads what the adapter says about itself.
 * - framing.h      How frames travel in transfers, with ecm.h as the rules of ECM.
 * - pipes.h        The two bulk endpoints as pipes of the host controller driver.
 * - notify.h       Link reports from the interrupt endpoint.
 * - events.h       The lock rule between the event loop and the adapter lock.
 *
 * The driver has no hardware of its own: no registers, no interrupt and no
 * DMA context. The USB host controller driver, another program, moves the
 * frames. The shared Ethernet code (../common) speaks the netadapter
 * contract with the client and calls this driver through the six callbacks
 * of device.c.
 */

#ifndef __USB_CDC_H__
#define __USB_CDC_H__

#include <ddk/devices/usb.h>
#include <usb/usb.h>
#include <ds/list.h>
#include <time.h>

#include <ddk/eth/netadapter.h>
#include "descriptors.h"
#include "ecm.h"
#include "events.h"
#include "framing.h"
#include "notify.h"
#include "pipes.h"

/**
 * @brief Life of an adapter, protected by the adapter lock.
 */
enum UsbCdcState {
    // Descriptors read, adapter registered with the shared code, no pipes.
    USBCDC_CREATED,
    // Data interface selected and pipes open. Receive slots wait in the driver.
    USBCDC_PREPARED,
    // Slots are with the controller.
    USBCDC_RUNNING,
    // No new requests. The pipes are being flushed and closed.
    USBCDC_STOPPING,
    // The device was pulled. Nothing is submitted again. The adapter stays
    // registered so the client can still stop and close its session.
    USBCDC_GONE
};

/**
 * @brief Which setting of the data interface the device has. The setting
 * with the endpoints is selected once, before the first session, and kept, so
 * the data toggles of the device and of the controller stay in step.
 */
enum UsbCdcDataInterface {
    USBCDC_DATA_IDLE,
    USBCDC_DATA_SELECTED
};

/**
 * @brief Whether the client has been told the link state the driver holds.
 */
enum UsbCdcLinkReport {
    USBCDC_LINK_REPORT_DUE,
    USBCDC_LINK_REPORT_DONE
};

/**
 * @brief Whether the client has been told with a fault that the device is gone.
 *
 * A pull is normally followed by the removal of the device within milliseconds
 * (OnDeviceRemove), and the client then hears of it from the device manager. So
 * the fault waits. It is still needed when no removal comes, as after a failure
 * of the USB controller, which looks the same to this driver.
 */
enum UsbCdcGoneFault {
    USBCDC_GONE_FAULT_NOT_DUE,
    // The worker sends the fault at UsbCdcAdapter_t.GoneFaultTime.
    USBCDC_GONE_FAULT_DUE,
    USBCDC_GONE_FAULT_SENT
};

typedef struct UsbCdcAdapter {
    // Entry in the list of adapters. The key is the device ID.
    element_t                   Header;
    // The device description from the device manager, freed with the adapter.
    UsbDevice_t*                Device;
    EthernetDevice_t            Ethernet;
    enum UsbCdcState            State;
    enum UsbCdcDataInterface    DataInterface;
    struct UsbCdcDescription    Description;
    const struct UsbCdcFraming* Framing;
    uint8_t                     Mac[6];
    // Bulk IN and bulk OUT.
    UsbCdcPipe_t                Receive;
    UsbCdcPipe_t                Transmit;
    UsbCdcNotify_t              Notify;
    enum UsbCdcLinkReport       LinkReport;
    // UsbCdcNotify_t.Changes at the last report to the client.
    uint32_t                    LinkChangesReported;
    enum UsbCdcGoneFault        GoneFault;
    // Monotonic time. Only valid while GoneFault is USBCDC_GONE_FAULT_DUE.
    struct timespec             GoneFaultTime;
} UsbCdcAdapter_t;

/**
 * @brief Reads the descriptors and the MAC address of a USB device and
 * registers it as an Ethernet adapter. The caller holds the adapter lock.
 *
 * The link reports are not started here, see UsbCdcAdapterStart.
 *
 * @param device Description of the USB device. Kept until the adapter is
 *               destroyed, and not freed on failure.
 * @param adapterOut Receives the adapter.
 * @return OS_EOK, OS_ENOTSUPPORTED for a device that is not an Ethernet
 *         adapter this driver can run, or the error of the step that
 *         failed. Every failure is logged here.
 */
__EXTERN oserr_t
UsbCdcAdapterCreate(
    _In_  UsbDevice_t*      device,
    _Out_ UsbCdcAdapter_t** adapterOut);

/**
 * @brief Starts the link reports of an adapter. Called once the adapter is
 * in the list of adapters, so that no report is missed. The caller holds the
 * adapter lock.
 * @return OS_EOK, or the error of the periodic transfer.
 */
__EXTERN oserr_t
UsbCdcAdapterStart(
    _In_ UsbCdcAdapter_t* adapter);

/**
 * @brief Stops an adapter and releases what it holds, but for the memory of
 * the adapter itself and its device description. The caller holds the
 * adapter lock, and takes the adapter out of the list and frees both
 * afterwards.
 *
 * What is done depends on the reason:
 * DeviceRemoveGone:              the detach of the device has ended its
 *                                transfers and unmapped its pipes. Each open
 *                                pipe is flushed once, which frees its record
 *                                in the host controller driver. The client gets
 *                                no fault, as the device manager tells it.
 * DeviceRemoveGoneBusNotStopped: no request is made. The client gets a fault,
 *                                as the device manager does not tell it. The
 *                                buffer of the link reports is never freed, as
 *                                the controller may still write it. The host
 *                                controller driver has its own view of the
 *                                packet memory, which this driver cannot end.
 * DeviceRemoveLeaving:           the pipes are flushed and closed, and the
 *                                link reports are taken back.
 *
 * @return OS_EOK. Otherwise the error of the stop or of the release of the
 *         packet memory, with the adapter still in use. The call can be made
 *         again.
 */
__EXTERN oserr_t
UsbCdcAdapterDestroy(
    _In_ UsbCdcAdapter_t*        adapter,
    _In_ enum DeviceRemoveReason reason);

/**
 * @brief One pass of the worker: handles the results of the pipes, restarts
 * a stalled interrupt endpoint, tells the client a changed link, and sends the
 * fault of a pulled adapter that nobody has removed in time. The caller holds
 * the adapter lock.
 */
__EXTERN void
UsbCdcAdapterProcess(
    _In_ UsbCdcAdapter_t* adapter);

/**
 * @brief Offers a pipe_results event to an adapter. Called on the event loop
 * job with the events lock held.
 * @return true when the event belonged to a pipe of this adapter and left a
 *         result for the worker.
 */
__EXTERN bool
UsbCdcAdapterStoreResults(
    _In_ UsbCdcAdapter_t*                  adapter,
    _In_ uint32_t                          pipeId,
    _In_ uint32_t                          round,
    _In_ const struct ctt_usb_pipe_result* results,
    _In_ uint32_t                          count);

/**
 * @brief Offers a transfer_status event to an adapter. Called on the event
 * loop job with the events lock held.
 * @return true when the event belonged to this adapter and left work for the
 *         worker.
 */
__EXTERN bool
UsbCdcAdapterStoreTransfer(
    _In_ UsbCdcAdapter_t*     adapter,
    _In_ uuid_t               transferId,
    _In_ enum USBTransferCode transferStatus,
    _In_ size_t               dataIndex);

#endif //!__USB_CDC_H__
