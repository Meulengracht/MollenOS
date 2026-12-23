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
 * What a USB CDC Ethernet adapter says about itself in its configuration
 * descriptor, and the MAC address it keeps in a string. The code here only
 * reads bytes that were fetched before. It makes no request to the device.
 *
 * Every byte comes from the device, so every length and every index is
 * checked against the bytes that were read.
 */

#ifndef __USB_CDC_DESCRIPTORS_H__
#define __USB_CDC_DESCRIPTORS_H__

#include <os/osdefs.h>

// Class codes of the two interfaces of a CDC Ethernet function, and the
// subclass of the control interface for ECM (Ethernet Control Model).
#define USBCDC_CLASS_CONTROL 0x02
#define USBCDC_CLASS_DATA    0x0A
#define USBCDC_SUBCLASS_ECM  0x06

// Class descriptors of the control interface (bDescriptorType CS_INTERFACE)
// and the subtypes this driver reads.
#define USBCDC_DESCRIPTOR_CS_INTERFACE 0x24
#define USBCDC_SUBTYPE_UNION           0x06
#define USBCDC_SUBTYPE_ETHERNET        0x0F

/**
 * @brief One endpoint of the adapter. Address is 0 when the adapter does not
 * have the endpoint.
 */
struct UsbCdcEndpoint {
    // bEndpointAddress: the endpoint number with the direction bit (0x80 is IN).
    uint8_t  Address;
    // bmAttributes and wMaxPacketSize as the device sent them.
    uint8_t  Attributes;
    uint16_t PacketField;
    // Bytes in one packet: the low 11 bits of wMaxPacketSize.
    uint16_t MaxPacketSize;
    // bInterval, the poll interval of an interrupt endpoint.
    uint8_t  Interval;
    // bMaxBurst of the SuperSpeed companion descriptor that follows the
    // endpoint, or 0 without one. The endpoint moves up to bMaxBurst + 1
    // packets in one burst.
    uint8_t  MaxBurst;
};

/**
 * @brief The parts of a configuration that make up the Ethernet function.
 */
struct UsbCdcDescription {
    // bInterfaceNumber of the control interface and of the data interface.
    uint8_t               ControlInterface;
    uint8_t               DataInterface;
    // bAlternateSetting of the data interface that has the two bulk endpoints.
    uint8_t               DataSetting;
    // Index of the string that holds the MAC address as 12 hex digits.
    uint8_t               MacString;
    // Largest frame the adapter takes, without the checksum at its end.
    uint16_t              MaxSegmentSize;
    struct UsbCdcEndpoint BulkIn;
    struct UsbCdcEndpoint BulkOut;
    // Reports link changes. Optional, see UsbCdcEndpoint.Address.
    struct UsbCdcEndpoint Interrupt;
};

/**
 * @brief Why a configuration is, or is not, an Ethernet adapter this driver
 * can run.
 */
enum UsbCdcDescriptorResult {
    USBCDC_DESCRIPTORS_OK,
    // No interface with the CDC class and the ECM subclass. A CDC serial
    // adapter ends here.
    USBCDC_DESCRIPTORS_NO_CONTROL,
    // The control interface has no union descriptor, so the data interface
    // is not known.
    USBCDC_DESCRIPTORS_NO_UNION,
    // The control interface has no Ethernet descriptor, or the descriptor
    // names no MAC string.
    USBCDC_DESCRIPTORS_NO_ETHERNET,
    // The adapter cannot take a full Ethernet frame of 1514 bytes.
    USBCDC_DESCRIPTORS_SMALL_SEGMENT,
    // The interface the union descriptor names is missing, is not a CDC data
    // interface, or has no setting with a bulk IN and a bulk OUT endpoint.
    USBCDC_DESCRIPTORS_NO_DATA
};

/**
 * @brief Finds the Ethernet function in the bytes of a configuration
 * descriptor.
 * @param bytes The configuration descriptor with everything that follows it.
 * @param length Number of bytes.
 * @param description Receives the function. Zeroed on failure.
 * @return USBCDC_DESCRIPTORS_OK, or the first thing that is missing.
 */
__EXTERN enum UsbCdcDescriptorResult
UsbCdcDescriptorsParse(
    _In_  const uint8_t*            bytes,
    _In_  size_t                    length,
    _Out_ struct UsbCdcDescription* description);

/**
 * @brief Describes a result of UsbCdcDescriptorsParse for a log line.
 * @return A short text without a period at its end.
 */
__EXTERN const char*
UsbCdcDescriptorsResultText(
    _In_ enum UsbCdcDescriptorResult result);

/**
 * @brief Reads the MAC address from the text of the MAC string.
 * @param text The string as UTF-8. It must be 12 hex digits and nothing else.
 * @param mac Receives the six bytes. Unchanged on failure.
 * @return OS_EOK, or OS_EINVALPARAMS for a text that is not 12 hex digits,
 *         for the address zero and for a group address (the lowest bit of
 *         the first byte is set), which no adapter may have as its own.
 */
__EXTERN oserr_t
UsbCdcDescriptorsParseMac(
    _In_  const char* text,
    _Out_ uint8_t*    mac);

#endif //!__USB_CDC_DESCRIPTORS_H__
