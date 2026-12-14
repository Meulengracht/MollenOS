/**
 * MollenOS
 *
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

#define __TRACE

#include <ddk/utils.h>
#include "hid.h"
#include <internal/_utils.h>
#include <usb/usb.h>
#include <stdlib.h>

#include <gracht/link/vali.h>
#include <ctt_usbhost_service_client.h>

static struct {
    uuid_t driverId;
    int    references;
} g_Subscriptions[16] = { { 0 } };

static void*
memdup(void* mem, size_t size)
{
    void* dup = malloc(size);
    if (!dup) {
        return NULL;
    }
    memcpy(dup, mem, size);
    return dup;
}

static void __SubscribeToController(uuid_t driverId)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(driverId);
    int    foundIndex = -1;

    for (int i = 0; i < 16; i++) {
        if (g_Subscriptions[i].driverId == driverId) {
            g_Subscriptions[i].references++;
            return;
        }
        if (foundIndex == -1 && !g_Subscriptions[i].driverId) {
            foundIndex = i;
        }
    }

    if (foundIndex == -1) {
        ERROR("__SubscribeToController subscription table is full");
        return;
    }

    ctt_usbhost_subscribe(GetGrachtClient(), &msg.base);
    g_Subscriptions[foundIndex].driverId   = driverId;
    g_Subscriptions[foundIndex].references = 1;
}

static void __UnsubscribeToController(uuid_t driverId)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(driverId);

    for (int i = 0; i < 16; i++) {
        if (g_Subscriptions[i].driverId == driverId) {
            g_Subscriptions[i].references--;
            if (!g_Subscriptions[i].references) {
                g_Subscriptions[i].driverId = 0;
                ctt_usbhost_unsubscribe(GetGrachtClient(), &msg.base);
            }
            return;
        }
    }
}

static inline int __IsSupportedInterface(
    _In_ usb_device_interface_setting_t* interface)
{
    TRACE("__IsSupportedInterface(interface=0x%" PRIxIN ")", interface);

    // Verify class is HID
    if (interface->base.Class != USB_CLASS_HID) {
        ERROR("__IsSupportedInterface interface->class 0x%x != 0x%x",
              interface->base.Class, USB_CLASS_HID);
        return 0;
    }
    
    // Verify the subclass
    if (interface->base.Subclass != HID_SUBCLASS_NONE &&
        interface->base.Subclass != HID_SUBCLASS_BOOT) {
        ERROR("__IsSupportedInterface unsupported HID subclass 0x%x",
              interface->base.Subclass);
        return 0;
    }
    
    // The generic HID parser can handle report streams for boot and report-mode
    // devices regardless of the exact protocol value. Narrow protocol gating here
    // would reject valid HID devices whose behavior is correctly described by the
    // report descriptor instead of the interface protocol field.
    return 1;
}

static inline void __GetDeviceProtocol(
    _In_ HIDDevice_t*                    hidDevice,
    _In_ usb_device_interface_setting_t* interface)
{
    TRACE("__GetDeviceProtocol(hidDevice=0x%" PRIxIN ", interface=0x%" PRIxIN ")",
          hidDevice, interface);

    TRACE("interface->Protocol=%u, interface->Class=%u, interface->Subclass=%u",
          interface->base.Protocol, interface->base.Class, interface->base.Subclass);
    TRACE("interface->AlternativeSetting=%u, interface->NumInterface=%u, interface->NumEndpoints=%u",
          interface->base.AlternativeSetting, interface->base.NumInterface, interface->base.NumEndpoints);

    hidDevice->InterfaceId      = interface->base.NumInterface;
    hidDevice->InterfaceSetting = interface->base.AlternativeSetting;
    hidDevice->CurrentProtocol  = HID_DEVICE_PROTOCOL_REPORT;
    if (interface->base.Subclass == HID_SUBCLASS_BOOT) {
        hidDevice->CurrentProtocol = HID_DEVICE_PROTOCOL_BOOT;
    }
}

static int __SelectInterface(
    _In_ HIDDevice_t*                    hidDevice,
    _In_ usb_device_interface_setting_t* interface)
{
    enum USBTransferCode status;

    if (interface->base.AlternativeSetting == 0) {
        return 1;
    }

    status = UsbExecutePacket(
            &hidDevice->Base->DeviceContext,
            USBPACKET_DIRECTION_INTERFACE,
            USBPACKET_TYPE_SET_INTERFACE,
            interface->base.AlternativeSetting,
            0,
            interface->base.NumInterface,
            0,
            NULL
    );
    if (status != USBTRANSFERCODE_SUCCESS) {
        ERROR("__SelectInterface failed to select interface %u setting %u: %u",
              interface->base.NumInterface, interface->base.AlternativeSetting, status);
        return 0;
    }
    return 1;
}

static void __GetDeviceConfiguration(
    _In_ HIDDevice_t* hidDevice)
{
    usb_device_configuration_t configuration;
    enum USBTransferCode        status;
    int                        i, j, k;
    int                        found = 0;
    TRACE("__GetDeviceConfiguration(hidDevice=0x%" PRIxIN ")", hidDevice);
    
    status = UsbGetActiveConfigDescriptor(&hidDevice->Base->DeviceContext, &configuration);
    if (status != USBTRANSFERCODE_SUCCESS) {
        return;
    }

    TRACE("configuration.ConfigurationValue=%u, configuration.Attributes=%u, configuration.NumInterfaces=%u",
          configuration.base.ConfigurationValue, configuration.base.Attributes,
          configuration.base.NumInterfaces);
    
    for (i = 0; i < configuration.base.NumInterfaces; i++) {
        for (k = 0; k < configuration.interfaces[i].settings_count && !found; k++) {
            usb_device_interface_setting_t* interface = &configuration.interfaces[i].settings[k];
            if (__IsSupportedInterface(interface)) {
                for (j = 0; j < interface->base.NumEndpoints; j++) {
                    usb_endpoint_descriptor_t* endpoint = &interface->endpoints[j];
                    if (USB_ENDPOINT_TYPE(endpoint) == USB_ENDPOINT_INTERRUPT &&
                        (endpoint->Address & USB_ENDPOINT_ADDRESS_IN)) {
                        usb_endpoint_descriptor_t* interrupt =
                                memdup(endpoint, sizeof(usb_endpoint_descriptor_t));
                        if (!interrupt) {
                            break;
                        }
                        if (!__SelectInterface(hidDevice, interface)) {
                            free(interrupt);
                            break;
                        }
                        if (hidDevice->Interrupt) {
                            free(hidDevice->Interrupt);
                        }
                        hidDevice->Interrupt = interrupt;
                        __GetDeviceProtocol(hidDevice, interface);
                        found = 1;
                        break;
                    }
                }
            }
        }
    }
    
    UsbFreeConfigDescriptor(&configuration);
}

// Logs the start line of a device. The line names the USB device, the
// interface the driver uses, what the report descriptor says the device is,
// and its input reports. It is the only line of a device that starts well.
static void
__LogDeviceStart(
    _In_ HIDDevice_t* hidDevice)
{
    char collections[96];

    HidDescribeCollections(hidDevice, &collections[0], sizeof(collections));
    DEBUG("HID %u: usb %04x:%04x interface %u, %s, %u report%s, up to %" PRIuIN " bytes",
          hidDevice->Base->Base.Id,
          hidDevice->Base->Base.VendorId,
          hidDevice->Base->Base.ProductId,
          hidDevice->InterfaceId,
          &collections[0],
          hidDevice->InputReportCount,
          hidDevice->InputReportCount == 1 ? "" : "s",
          hidDevice->ReportLength
    );
}

HIDDevice_t*
HIDDeviceCreate(
    _In_ UsbDevice_t* usbDevice)
{
    HIDDevice_t* hidDevice;
    oserr_t      oserr;

    TRACE("HIDDeviceCreate(usbDevice=0x%" PRIxIN ")", usbDevice);

    hidDevice = (HIDDevice_t*)malloc(sizeof(HIDDevice_t));
    if (!hidDevice) {
        return NULL;
    }

    memset(hidDevice, 0, sizeof(HIDDevice_t));
    ELEMENT_INIT(&hidDevice->Header, (uintptr_t)usbDevice->Base.Id, hidDevice);
    hidDevice->Base       = usbDevice;
    hidDevice->TransferId = UUID_INVALID;

    __GetDeviceConfiguration(hidDevice);
    
    // Make sure we at-least found an interrupt endpoint
    if (!hidDevice->Interrupt) {
        ERROR("HIDDeviceCreate HID endpoint (in, interrupt) did not exist");
        goto error_exit;
    }

    // The host controller driver fills the buffer one packet slot at a time
    // and starts over at the beginning when the next slot would pass the
    // end of the transfer. A packet is the endpoint's maximum packet size
    // times its transactions per microframe. The transfer covers a whole
    // number of slots, so every slot can take a full packet.
    hidDevice->PacketSize = (size_t)USB_ENDPOINT_MPS(hidDevice->Interrupt) *
            (USB_ENDPOINT_BANDWIDTH(hidDevice->Interrupt));
    if (hidDevice->PacketSize == 0 || hidDevice->PacketSize > HID_INTERRUPT_BUFFER_SIZE) {
        ERROR("HIDDeviceCreate packet size %" PRIuIN " of the interrupt endpoint is not supported",
              hidDevice->PacketSize);
        goto error_exit;
    }
    hidDevice->TransferLength = HID_INTERRUPT_BUFFER_SIZE -
            (HID_INTERRUPT_BUFFER_SIZE % hidDevice->PacketSize);

    // Setup device
    if (HidSetupGeneric(hidDevice) != OS_EOK) {
        ERROR("HIDDeviceCreate failed to setup the generic hid device");
        goto error_exit;
    }

    // Each report is read from one packet slot. A report that is longer than
    // a packet arrives in several packets, which this driver does not join.
    if (hidDevice->ReportLength > hidDevice->PacketSize) {
        WARNING("HID %u: reports of up to %" PRIuIN " bytes are longer than the %" PRIuIN
                "-byte packets of the interrupt endpoint, longer reports are read wrongly",
                hidDevice->Base->Base.Id, hidDevice->ReportLength, hidDevice->PacketSize);
    }

    // Reset interrupt ep
    if (UsbEndpointReset(&hidDevice->Base->DeviceContext,
            USB_ENDPOINT_ADDRESS(hidDevice->Interrupt->Address)) != OS_EOK) {
        ERROR("HIDDeviceCreate failed to reset endpoint (interrupt)");
        goto error_exit;
    }

    // Allocate a ringbuffer for use
    if (BufferPoolAllocate(UsbRetrievePool(), HID_INTERRUPT_BUFFER_SIZE, (void**)&hidDevice->Buffer) != OS_EOK) {
        ERROR("HIDDeviceCreate failed to allocate reusable buffer (interrupt-buffer)");
        goto error_exit;
    }
    hidDevice->BufferSize = HID_INTERRUPT_BUFFER_SIZE;

    // Subscripe to the usb controller for events
    __SubscribeToController(usbDevice->DeviceContext.controller_driver_id);

    // Install interrupt pipe
    UsbTransferInitialize(
        &hidDevice->Transfer,
        &hidDevice->Base->DeviceContext,
        hidDevice->Interrupt,
        USBTRANSFER_TYPE_INTERRUPT,
        USBTRANSFER_DIRECTION_IN,
        0,
        BufferPoolHandle(UsbRetrievePool()),
        BufferPoolOffset(UsbRetrievePool(), hidDevice->Buffer),
        hidDevice->TransferLength
    );

    oserr = UsbTransferQueuePeriodic(&hidDevice->Base->DeviceContext, &hidDevice->Transfer, &hidDevice->TransferId);
    if (oserr != OS_EOK) {
        ERROR("HIDDeviceCreate failed to install interrupt transfer: %u", oserr);
        goto error_exit;
    }

    __LogDeviceStart(hidDevice);
    return hidDevice;

error_exit:
    if (hidDevice != NULL) {
        HIDDeviceDestroy(hidDevice);
    }
    return NULL;
}

void
HIDDeviceDestroy(
    _In_ HIDDevice_t* hidDevice)
{
    // Destroy the interrupt channel
    if (hidDevice->TransferId != UUID_INVALID) {
        UsbTransferDequeuePeriodic(&hidDevice->Base->DeviceContext, hidDevice->TransferId);
    }

    __UnsubscribeToController(hidDevice->Base->DeviceContext.controller_driver_id);

    if (hidDevice->Buffer != NULL) {
        BufferPoolFree(UsbRetrievePool(), hidDevice->Buffer);
    }
    free(hidDevice->Interrupt);
    HidCollectionCleanup(hidDevice);
    free(hidDevice);
}

// Logs the first failed report transfer of a device. Later failures are only
// counted, as they could come with every poll of the endpoint.
static void
__LogTransferFailure(
    _In_ HIDDevice_t*         hidDevice,
    _In_ enum USBTransferCode transferStatus)
{
    hidDevice->FailedTransfers++;
    if (hidDevice->FailedTransfers == 1) {
        WARNING("HID %u: a report transfer failed with code %u, later failures are not logged",
                hidDevice->Base->Base.Id, transferStatus);
    }
}

// A stalled interrupt endpoint delivers no more reports until the halt is
// cleared on the device, the endpoint is reset on the host controller and
// the periodic transfer is started again, in that order.
static void
__RecoverStall(
    _In_ HIDDevice_t* hidDevice)
{
    uint8_t              endpoint = USB_ENDPOINT_ADDRESS(hidDevice->Interrupt->Address);
    enum USBTransferCode status;
    oserr_t              oserr;

    status = UsbClearFeature(
        &hidDevice->Base->DeviceContext,
        USBPACKET_DIRECTION_ENDPOINT,
        endpoint,
        USB_FEATURE_HALT
    );
    if (status != USBTRANSFERCODE_SUCCESS) {
        ERROR("HID %u: clearing the halt of the interrupt endpoint failed with code %u",
              hidDevice->Base->Base.Id, status);
        return;
    }

    oserr = UsbEndpointReset(&hidDevice->Base->DeviceContext, endpoint);
    if (oserr != OS_EOK) {
        ERROR("HID %u: resetting the interrupt endpoint failed: %u", hidDevice->Base->Base.Id, oserr);
        return;
    }

    oserr = UsbTransferResetPeriodic(
        &hidDevice->Base->DeviceContext,
        hidDevice->TransferId
    );
    if (oserr != OS_EOK) {
        ERROR("HID %u: restarting the interrupt transfer failed: %u", hidDevice->Base->Base.Id, oserr);
    }
}

// Logs the line of the first input report of a device, once. For a keyboard
// it names the first key usage the report holds.
static void
__LogFirstReport(
    _In_ HIDDevice_t* hidDevice)
{
    if (!HidIsKeyboard(hidDevice)) {
        DEBUG("HID %u: first input report, %" PRIuIN " bytes",
              hidDevice->Base->Base.Id, hidDevice->ReportLength);
    }
    else if (hidDevice->FirstKeyUsage != 0) {
        DEBUG("HID %u: first input report, %" PRIuIN " bytes, key usage 0x%x",
              hidDevice->Base->Base.Id, hidDevice->ReportLength, hidDevice->FirstKeyUsage);
    }
    else {
        DEBUG("HID %u: first input report, %" PRIuIN " bytes, no key",
              hidDevice->Base->Base.Id, hidDevice->ReportLength);
    }
}

void
HidInterrupt(
    _In_ HIDDevice_t*        hidDevice,
    _In_ enum USBTransferCode transferStatus,
    _In_ size_t              dataIndex)
{
    if (transferStatus != USBTRANSFERCODE_SUCCESS) {
        __LogTransferFailure(hidDevice, transferStatus);
        if (transferStatus == USBTRANSFERCODE_STALL) {
            __RecoverStall(hidDevice);
        }
        return;
    }

    if (!hidDevice->Collection) {
        return;
    }

    // Perform the report parse
    if (!HidHandleReportEvent(hidDevice, hidDevice->Collection, dataIndex)) {
        return;
    }

    // Store previous index
    hidDevice->PreviousDataIndex = dataIndex;
    hidDevice->PreviousDataValid = 1;

    if (hidDevice->InputState == HID_INPUT_WAITING) {
        __LogFirstReport(hidDevice);
        hidDevice->InputState = HID_INPUT_STARTED;
    }
}
