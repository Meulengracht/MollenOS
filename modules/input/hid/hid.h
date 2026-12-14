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

#include <ddk/devices/usb.h>
#include <ds/list.h>
#include <os/osdefs.h>
#include "../hid-common/hid.h"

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
 * @brief One USB HID interface that the driver serves.
 *
 * State is the part of the HID common library: the parsed report descriptor,
 * the previous report and the first-report line. Buffer holds the reports,
 * one per packet slot of PacketSize bytes. The transfer uses the first
 * TransferLength bytes of it, a multiple of PacketSize.
 */
typedef struct HIDDevice {
    UsbDevice_t*  Base;
    element_t     Header;
    USBTransfer_t Transfer;
    uuid_t        TransferId;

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

/* HIDDeviceCreate
 * Initializes a new hid-device from the given usb-device */
__EXTERN
HIDDevice_t*
HIDDeviceCreate(
    _In_ UsbDevice_t *usbDevice);

/* HIDDeviceDestroy
 * Destroys an existing hid device instance and cleans up
 * any resources related to it */
__EXTERN void
HIDDeviceDestroy(
    _In_ HIDDevice_t *hidDevice);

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
 * The first failed packet is logged, later ones are only counted. A stall
 * clears the halt of the endpoint and starts the transfer again.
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

#endif //!__USB_HID_H__
