/**
 * Copyright 2017, Philip Meulengracht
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
 *
 * Human Input Device Driver (Generic)
 */

#ifndef __USB_HID_H__
#define __USB_HID_H__

#include <ddk/devices/device.h>
#include <ddk/devices/usb.h>
#include <usb/usb.h>
#include <ds/list.h>
#include <os/osdefs.h>
#include <ddk/hid/hid.h>

/* HID Class Definitions 
 * Contains generic magic constants and definitions */
#define HID_CLASS                           0x3

/* HID Subclass Definitions 
 * Contains generic magic constants and definitions */
#define HID_SUBCLASS_NONE                   0x0
#define HID_SUBCLASS_BOOT                   0x1

/* HID Protocol Definitions 
 * Contains generic magic constants and definitions */
#define HID_PROTOCOL_NONE                   0x0
#define HID_PROTOCOL_KEYBOARD               0x1
#define HID_PROTOCOL_MOUSE                  0x2

/* HID bRequest Definitions 
 * Contains generic magic constants and definitions */
#define HID_GET_REPORT                      0x1
#define HID_GET_IDLE                        0x2
#define HID_GET_PROTOCOL                    0x3
#define HID_SET_REPORT                      0x9
#define HID_SET_IDLE                        0xA
#define HID_SET_PROTOCOL                    0xB

/* HID Descriptor Definitions 
 * Contains generic magic constants and definitions */
#define DESCRIPTOR_TYPE_HID                 0x21
#define DESCRIPTOR_TYPE_REPORT              0x22

/**
 * UsbHidDescriptor
 * A descriptor containing the setup of the HID device and it's physical layout.
 */
PACKED_TYPESTRUCT(UsbHidDescriptor, {
    uint8_t                         Length;
    uint8_t                         Type;
    uint16_t                        BcdHid;
    uint8_t                         CountryCode;
    uint8_t                         NumDescriptors;
    uint8_t                         ClassDescriptorType;
    uint16_t                        ClassDescriptorLength;
});

#define HID_DEVICE_PROTOCOL_BOOT   0
#define HID_DEVICE_PROTOCOL_REPORT 1

// Size of the interrupt buffer that holds the reports of a device.
#define HID_INTERRUPT_BUFFER_SIZE 0x400

/**
 * @brief Where a device is in its life in this driver. main.c changes it.
 * HID_DEVICE_STARTING: the job that got the device sets it up. Its reports are
 *     not read yet.
 * HID_DEVICE_READY:    the device is set up and its reports are read.
 * HID_DEVICE_LEAVING:  the device is torn down, or will be by the job that
 *     still sets it up. Nothing new is started for it.
 */
enum HIDDeviceState {
    HID_DEVICE_STARTING,
    HID_DEVICE_READY,
    HID_DEVICE_LEAVING
};

/**
 * @brief Where the recovery of a stalled interrupt endpoint stands. The recovery
 * waits for answers, so it runs in a job of its own. main.c changes this.
 * HID_RECOVERY_IDLE:          no job of the recovery uses the device.
 * HID_RECOVERY_QUEUED:        the job is queued and has not looked at the device yet.
 * HID_RECOVERY_RUNNING:       the job recovers the endpoint.
 * HID_RECOVERY_STALLED_AGAIN: the job recovers the endpoint, and another stall
 *                             came in. The job then recovers it once more.
 * The device is not torn down before the state is HID_RECOVERY_IDLE again.
 */
enum HIDRecoveryState {
    HID_RECOVERY_IDLE,
    HID_RECOVERY_QUEUED,
    HID_RECOVERY_RUNNING,
    HID_RECOVERY_STALLED_AGAIN
};

/**
 * @brief One USB HID interface that the driver serves.
 *
 * RunState, RemoveReason and Recovery belong to main.c. RemoveReason is valid
 * when a removal has set HID_DEVICE_LEAVING during the setup.
 * State is the part of the HID common library: the parsed report descriptor,
 * the previous report and the first-report line. Buffer holds the reports,
 * one per packet slot of PacketSize bytes. The transfer uses the first
 * TransferLength bytes of it, a multiple of PacketSize.
 */
typedef struct HIDDevice {
    UsbDevice_t*            Base;
    element_t               Header;
    enum HIDDeviceState     RunState;
    enum DeviceRemoveReason RemoveReason;
    enum HIDRecoveryState   Recovery;
    USBTransfer_t           Transfer;
    uuid_t                  TransferId;

    HIDState_t                 State;
    uintptr_t*                 Buffer;
    size_t                     BufferSize;
    size_t                     TransferLength;
    size_t                     PacketSize;
    unsigned int               FailedTransfers;

    uint8_t                    InterfaceId;
    uint8_t                    InterfaceSetting;
    uint8_t                    CurrentProtocol;
    usb_endpoint_descriptor_t* Interrupt;
} HIDDevice_t;

/**
 * @brief Allocates a device in HID_DEVICE_STARTING. Sends nothing to it.
 *
 * @param usbDevice Description from from_sys_device. It is freed with the
 *                  device, or here when the allocation fails.
 * @return The device, or NULL when there is no memory for it.
 */
__EXTERN HIDDevice_t*
HIDDeviceCreate(
    _In_ UsbDevice_t* usbDevice);

/**
 * @brief Sets a device up and starts the transfer of its reports. Waits for
 * answers of the device, and other jobs run meanwhile. What a failed setup
 * leaves behind is released by HIDDeviceStop and HIDDeviceDestroy.
 *
 * @param hidDevice Device from HIDDeviceCreate.
 * @return OS_EOK when the reports are read, OS_ECANCELLED when the device left
 *         HID_DEVICE_STARTING during the setup, or another error. The step that
 *         failed is logged.
 */
__EXTERN oserr_t
HIDDeviceSetup(
    _In_ HIDDevice_t* hidDevice);

/**
 * @brief Ends the report transfer of a device and gives its buffer back. The
 * device must be in HID_DEVICE_LEAVING. May wait for the USB controller.
 *
 * What happens to the transfer depends on the reason:
 * DeviceRemoveGone:              the controller has ended it. Nothing is sent.
 * DeviceRemoveGoneBusNotStopped: nothing is sent, and the buffer is never
 *                                freed, as the controller may still write it.
 * DeviceRemoveLeaving:           the controller is asked to end it. If that
 *                                fails, the buffer is not freed either.
 *
 * @param hidDevice Device to stop, also one whose setup failed.
 * @param reason Why the device leaves.
 */
__EXTERN void
HIDDeviceStop(
    _In_ HIDDevice_t*            hidDevice,
    _In_ enum DeviceRemoveReason reason);

/**
 * @brief Frees a stopped device with its description. No other job may still
 * find it.
 *
 * @param hidDevice Device after HIDDeviceStop.
 */
__EXTERN void
HIDDeviceDestroy(
    _In_ HIDDevice_t* hidDevice);

/**
 *
 * @param hidDevice
 * @return
 */
__EXTERN oserr_t
HidSetupGeneric(
    _In_ HIDDevice_t *hidDevice);

/**
 *
 * @param hidDevice
 * @param protocol
 * @return
 */
__EXTERN oserr_t
HidGetProtocol(
        _In_ HIDDevice_t* hidDevice,
        _In_ uint8_t*     protocol);

/**
 *
 * @param hidDevice
 * @param protocol
 * @return
 */
__EXTERN oserr_t
HidSetProtocol(
    _In_ HIDDevice_t* hidDevice,
    _In_ uint8_t      protocol);

/* HidSetIdle
 * Changes the current situation of the device to idle. 
 * Set ReportId = 0 to apply to all reports. 
 * Set Duration = 0 to apply indefinite duration. Use this
 * to set the report time-out time, minimum value is device polling rate */
__EXTERN
oserr_t
HidSetIdle(
    _In_ HIDDevice_t* hidDevice,
    _In_ uint8_t      reportId,
    _In_ uint8_t      duration);

/**
 * @brief Handles one completed packet of the interrupt transfer. A good packet
 * is parsed as a report, and the first report of the device is logged once.
 * The first failed packet is logged, later ones are only counted. A cancelled
 * packet is no failure: the USB controller ends the transfer of a pulled device
 * with it. Packets of a device that is not HID_DEVICE_READY are ignored.
 * Never waits, as it runs in the job that reads the answers of the controller. A
 * stall is only counted here. HIDDeviceRecoverStall clears it.
 *
 * @param hidDevice Device that owns the transfer.
 * @param transferStatus Result of the packet.
 * @param dataIndex Offset of the packet's slot in the interrupt buffer.
 */
__EXTERN void
HidInterrupt(
    _In_ HIDDevice_t *hidDevice,
    _In_ enum USBTransferCode transferStatus,
    _In_ size_t dataIndex);

/**
 * @brief Gets a stalled interrupt endpoint going again. Clears the halt on the
 * device, resets the endpoint on the controller and starts the report transfer
 * again, in that order. Waits for the answer to each request, so it must not run
 * in the callback of an event. A step that fails is logged and ends the recovery.
 *
 * The device can be removed during each wait. The state of the device is looked
 * at after each one, and nothing more is sent when it left HID_DEVICE_READY.
 *
 * @param hidDevice Device whose memory stays valid during the call.
 */
__EXTERN void
HIDDeviceRecoverStall(
    _In_ HIDDevice_t* hidDevice);

#endif //!__USB_HID_H__
