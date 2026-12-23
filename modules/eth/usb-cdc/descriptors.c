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
 * Reads the configuration descriptor of a USB CDC Ethernet adapter. See
 * descriptors.h.
 */

#include <string.h>
#include <usb/usb.h>

#include "../common/netadapter.h"
#include "descriptors.h"

// Sizes of the descriptors read here, up to the last field this driver uses.
// A descriptor may be longer than this, and never shorter.
#define __INTERFACE_SIZE 9
#define __ENDPOINT_SIZE  7
#define __COMPANION_SIZE 3
#define __UNION_SIZE     5
#define __ETHERNET_SIZE  10

// The two low bits of bmAttributes are the transfer type of an endpoint.
#define __ENDPOINT_TYPE(attributes) ((attributes) & 0x3)

/**
 * @brief The interface descriptor the walk is inside of. Valid is false until
 * the first interface descriptor, and for one that is too short to read.
 */
struct __Interface {
    bool    Valid;
    uint8_t Number;
    uint8_t Setting;
    uint8_t Class;
    uint8_t Subclass;
};

static void
__ReadInterface(
    _In_  const uint8_t*      descriptor,
    _Out_ struct __Interface* interface)
{
    *interface = (struct __Interface) { 0 };
    if (descriptor[0] < __INTERFACE_SIZE) {
        return;
    }

    interface->Valid    = true;
    interface->Number   = descriptor[2];
    interface->Setting  = descriptor[3];
    interface->Class    = descriptor[5];
    interface->Subclass = descriptor[6];
}

// Reads an endpoint descriptor. Returns false for one that is too short, has
// endpoint number 0 (the control endpoint, which no interface may list) or
// carries no bytes per packet.
static bool
__ReadEndpoint(
    _In_  const uint8_t*         descriptor,
    _Out_ struct UsbCdcEndpoint* endpoint)
{
    *endpoint = (struct UsbCdcEndpoint) { 0 };
    if (descriptor[0] < __ENDPOINT_SIZE) {
        return false;
    }

    endpoint->Address       = descriptor[2];
    endpoint->Attributes    = descriptor[3];
    endpoint->PacketField   = (uint16_t)(descriptor[4] | ((uint16_t)descriptor[5] << 8));
    endpoint->MaxPacketSize = endpoint->PacketField & 0x7FF;
    endpoint->Interval      = descriptor[6];
    if (USB_ENDPOINT_ADDRESS(endpoint->Address) == 0 || endpoint->MaxPacketSize == 0) {
        *endpoint = (struct UsbCdcEndpoint) { 0 };
        return false;
    }
    return true;
}

static bool
__IsIn(
    _In_ const struct UsbCdcEndpoint* endpoint)
{
    return (endpoint->Address & USB_ENDPOINT_ADDRESS_IN) != 0;
}

// Reads the burst size from a SuperSpeed companion descriptor. It belongs to
// the endpoint right in front of it, which is NULL when that descriptor was
// not an endpoint this driver uses.
static void
__ReadCompanion(
    _In_ const uint8_t*         descriptor,
    _In_ struct UsbCdcEndpoint* endpoint)
{
    if (endpoint != NULL && descriptor[0] >= __COMPANION_SIZE) {
        endpoint->MaxBurst = descriptor[2];
    }
}

/**
 * @brief Finds the control interface and reads its union descriptor, its
 * Ethernet descriptor and its interrupt endpoint.
 */
static enum UsbCdcDescriptorResult
__FindControl(
    _In_    const uint8_t*            bytes,
    _In_    size_t                    length,
    _InOut_ struct UsbCdcDescription* description)
{
    usb_descriptor_walk_t  walk;
    const uint8_t*         descriptor;
    struct __Interface     interface = { 0 };
    struct UsbCdcEndpoint  endpoint;
    struct UsbCdcEndpoint* companionOf = NULL;
    bool                   inControl = false;
    bool                   controlFound = false;
    bool                   unionFound = false;
    bool                   ethernetFound = false;

    UsbDescriptorWalkStart(&walk, bytes, length);
    while ((descriptor = UsbDescriptorWalkNext(&walk)) != NULL) {
        if (descriptor[1] == USB_DESCRIPTOR_INTERFACE) {
            // The first ECM control interface is the one. Its descriptors end
            // at the next interface descriptor.
            if (controlFound) {
                break;
            }
            __ReadInterface(descriptor, &interface);
            inControl = interface.Valid && interface.Class == USBCDC_CLASS_CONTROL &&
                        interface.Subclass == USBCDC_SUBCLASS_ECM;
            if (inControl) {
                controlFound = true;
                description->ControlInterface = interface.Number;
            }
            companionOf = NULL;
            continue;
        }
        if (!inControl) {
            continue;
        }

        if (descriptor[1] == USB_DESCRIPTOR_SS_EP_CPN) {
            __ReadCompanion(descriptor, companionOf);
            companionOf = NULL;
            continue;
        }
        companionOf = NULL;

        if (descriptor[1] == USB_DESCRIPTOR_ENDPOINT) {
            if (description->Interrupt.Address == 0 && __ReadEndpoint(descriptor, &endpoint) &&
                __ENDPOINT_TYPE(endpoint.Attributes) == USB_ENDPOINT_INTERRUPT && __IsIn(&endpoint)) {
                description->Interrupt = endpoint;
                companionOf = &description->Interrupt;
            }
            continue;
        }
        if (descriptor[1] != USBCDC_DESCRIPTOR_CS_INTERFACE || descriptor[0] < 3) {
            continue;
        }

        if (descriptor[2] == USBCDC_SUBTYPE_UNION && !unionFound && descriptor[0] >= __UNION_SIZE) {
            // Byte 3 names the control interface again, byte 4 the first
            // interface that belongs to it, which is the data interface.
            unionFound = true;
            description->DataInterface = descriptor[4];
        } else if (descriptor[2] == USBCDC_SUBTYPE_ETHERNET && !ethernetFound &&
                   descriptor[0] >= __ETHERNET_SIZE) {
            ethernetFound = true;
            description->MacString      = descriptor[3];
            description->MaxSegmentSize = (uint16_t)(descriptor[8] | ((uint16_t)descriptor[9] << 8));
        }
    }

    if (!controlFound) {
        return USBCDC_DESCRIPTORS_NO_CONTROL;
    }
    if (!unionFound || description->DataInterface == description->ControlInterface) {
        return USBCDC_DESCRIPTORS_NO_UNION;
    }
    if (!ethernetFound || description->MacString == 0) {
        return USBCDC_DESCRIPTORS_NO_ETHERNET;
    }
    if (description->MaxSegmentSize < ETHERNET_FRAME_SIZE) {
        return USBCDC_DESCRIPTORS_SMALL_SEGMENT;
    }
    return USBCDC_DESCRIPTORS_OK;
}

/**
 * @brief Finds the first setting of the data interface that has a bulk IN
 * and a bulk OUT endpoint. A CDC data interface usually has an empty setting
 * 0 and its endpoints in setting 1.
 */
static enum UsbCdcDescriptorResult
__FindData(
    _In_    const uint8_t*            bytes,
    _In_    size_t                    length,
    _InOut_ struct UsbCdcDescription* description)
{
    usb_descriptor_walk_t  walk;
    const uint8_t*         descriptor;
    struct __Interface     interface = { 0 };
    struct UsbCdcEndpoint  endpoint;
    struct UsbCdcEndpoint* companionOf = NULL;
    bool                   inData = false;

    UsbDescriptorWalkStart(&walk, bytes, length);
    while ((descriptor = UsbDescriptorWalkNext(&walk)) != NULL) {
        if (descriptor[1] == USB_DESCRIPTOR_INTERFACE) {
            // The setting before this one had both endpoints.
            if (inData && description->BulkIn.Address != 0 && description->BulkOut.Address != 0) {
                return USBCDC_DESCRIPTORS_OK;
            }

            // A new setting starts without endpoints.
            __ReadInterface(descriptor, &interface);
            inData = interface.Valid && interface.Number == description->DataInterface &&
                     interface.Class == USBCDC_CLASS_DATA;
            description->DataSetting = inData ? interface.Setting : 0;
            description->BulkIn  = (struct UsbCdcEndpoint) { 0 };
            description->BulkOut = (struct UsbCdcEndpoint) { 0 };
            companionOf = NULL;
            continue;
        }
        if (!inData) {
            continue;
        }

        if (descriptor[1] == USB_DESCRIPTOR_SS_EP_CPN) {
            __ReadCompanion(descriptor, companionOf);
            companionOf = NULL;
            continue;
        }
        companionOf = NULL;

        if (descriptor[1] != USB_DESCRIPTOR_ENDPOINT || !__ReadEndpoint(descriptor, &endpoint) ||
            __ENDPOINT_TYPE(endpoint.Attributes) != USB_ENDPOINT_BULK) {
            continue;
        }

        // The first bulk endpoint of each direction is taken.
        if (__IsIn(&endpoint) && description->BulkIn.Address == 0) {
            description->BulkIn = endpoint;
            companionOf = &description->BulkIn;
        } else if (!__IsIn(&endpoint) && description->BulkOut.Address == 0) {
            description->BulkOut = endpoint;
            companionOf = &description->BulkOut;
        }
    }

    if (inData && description->BulkIn.Address != 0 && description->BulkOut.Address != 0) {
        return USBCDC_DESCRIPTORS_OK;
    }
    return USBCDC_DESCRIPTORS_NO_DATA;
}

enum UsbCdcDescriptorResult
UsbCdcDescriptorsParse(
    _In_  const uint8_t*            bytes,
    _In_  size_t                    length,
    _Out_ struct UsbCdcDescription* description)
{
    enum UsbCdcDescriptorResult result;

    *description = (struct UsbCdcDescription) { 0 };

    result = __FindControl(bytes, length, description);
    if (result == USBCDC_DESCRIPTORS_OK) {
        result = __FindData(bytes, length, description);
    }
    if (result != USBCDC_DESCRIPTORS_OK) {
        *description = (struct UsbCdcDescription) { 0 };
    }
    return result;
}

const char*
UsbCdcDescriptorsResultText(
    _In_ enum UsbCdcDescriptorResult result)
{
    switch (result) {
        case USBCDC_DESCRIPTORS_OK:
            return "it is an Ethernet adapter";
        case USBCDC_DESCRIPTORS_NO_CONTROL:
            return "it has no CDC Ethernet (ECM) control interface";
        case USBCDC_DESCRIPTORS_NO_UNION:
            return "its control interface names no data interface (no union descriptor)";
        case USBCDC_DESCRIPTORS_NO_ETHERNET:
            return "its control interface has no Ethernet descriptor with a MAC string";
        case USBCDC_DESCRIPTORS_SMALL_SEGMENT:
            return "it cannot take frames of 1514 bytes";
        case USBCDC_DESCRIPTORS_NO_DATA:
            return "its data interface has no setting with a bulk IN and a bulk OUT endpoint";
    }
    return "its descriptors could not be read";
}

// The value of one hex digit, or -1 for any other character.
static int
__HexValue(
    _In_ char digit)
{
    if (digit >= '0' && digit <= '9') {
        return digit - '0';
    }
    if (digit >= 'a' && digit <= 'f') {
        return digit - 'a' + 10;
    }
    if (digit >= 'A' && digit <= 'F') {
        return digit - 'A' + 10;
    }
    return -1;
}

oserr_t
UsbCdcDescriptorsParseMac(
    _In_  const char* text,
    _Out_ uint8_t*    mac)
{
    uint8_t bytes[6];
    uint8_t any = 0;
    int     high;
    int     low;

    // Stop at the first character that is not a hex digit, which also covers
    // a text that ends early.
    for (int i = 0; i < 6; i++) {
        high = __HexValue(text[i * 2]);
        if (high < 0) {
            return OS_EINVALPARAMS;
        }
        low = __HexValue(text[i * 2 + 1]);
        if (low < 0) {
            return OS_EINVALPARAMS;
        }
        bytes[i] = (uint8_t)((high << 4) | low);
        any |= bytes[i];
    }

    if (text[12] != '\0' || any == 0 || (bytes[0] & 0x01)) {
        return OS_EINVALPARAMS;
    }
    memcpy(mac, bytes, sizeof(bytes));
    return OS_EOK;
}
