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

    status = UsbSetInterface(
            &hidDevice->Base->DeviceContext,
            interface->base.NumInterface,
            interface->base.AlternativeSetting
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
// interface the driver uses, and what the report descriptor says the device
// is with its input reports (HIDStateDescribe). It is the only line of a
// device that starts well.
static void
__LogDeviceStart(
    _In_ HIDDevice_t* hidDevice)
{
    char description[128];

    HIDStateDescribe(&hidDevice->State, &description[0], sizeof(description));
    DEBUG("HID %u: usb %04x:%04x interface %u, %s",
          hidDevice->Base->Base.Id,
          hidDevice->Base->Base.VendorId,
          hidDevice->Base->Base.ProductId,
          hidDevice->InterfaceId,
          &description[0]
    );
}

// Frees a device description. from_sys_device copies every string of it.
static void
__FreeDescription(
    _In_ UsbDevice_t* usbDevice)
{
    free(usbDevice->Base.Identification.Description);
    free(usbDevice->Base.Identification.Manufacturer);
    free(usbDevice->Base.Identification.Product);
    free(usbDevice->Base.Identification.Revision);
    free(usbDevice->Base.Identification.Serial);
    free(usbDevice);
}

HIDDevice_t*
HIDDeviceCreate(
    _In_ UsbDevice_t* usbDevice)
{
    HIDDevice_t* hidDevice;

    TRACE("HIDDeviceCreate(usbDevice=0x%" PRIxIN ")", usbDevice);

    hidDevice = (HIDDevice_t*)malloc(sizeof(HIDDevice_t));
    if (!hidDevice) {
        ERROR("HIDDeviceCreate no memory for device %u", usbDevice->Base.Id);
        __FreeDescription(usbDevice);
        return NULL;
    }

    memset(hidDevice, 0, sizeof(HIDDevice_t));
    ELEMENT_INIT(&hidDevice->Header, (uintptr_t)usbDevice->Base.Id, hidDevice);
    hidDevice->Base       = usbDevice;
    hidDevice->RunState   = HID_DEVICE_STARTING;
    hidDevice->TransferId = UUID_INVALID;
    return hidDevice;
}

oserr_t
HIDDeviceSetup(
    _In_ HIDDevice_t* hidDevice)
{
    oserr_t oserr;

    __GetDeviceConfiguration(hidDevice);
    
    // Make sure we at-least found an interrupt endpoint
    if (!hidDevice->Interrupt) {
        ERROR("HIDDeviceSetup HID endpoint (in, interrupt) did not exist");
        return OS_ENOENT;
    }

    // The host controller driver fills the buffer one packet slot at a time
    // and starts over at the beginning when the next slot would pass the
    // end of the transfer. A packet is the endpoint's maximum packet size
    // times its transactions per microframe. The transfer covers a whole
    // number of slots, so every slot can take a full packet.
    hidDevice->PacketSize = (size_t)USB_ENDPOINT_MPS(hidDevice->Interrupt) *
            (USB_ENDPOINT_BANDWIDTH(hidDevice->Interrupt));
    if (hidDevice->PacketSize == 0 || hidDevice->PacketSize > HID_INTERRUPT_BUFFER_SIZE) {
        ERROR("HIDDeviceSetup packet size %" PRIuIN " of the interrupt endpoint is not supported",
              hidDevice->PacketSize);
        return OS_ENOTSUPPORTED;
    }
    hidDevice->TransferLength = HID_INTERRUPT_BUFFER_SIZE -
            (HID_INTERRUPT_BUFFER_SIZE % hidDevice->PacketSize);

    // Setup device
    oserr = HidSetupGeneric(hidDevice);
    if (oserr != OS_EOK) {
        ERROR("HIDDeviceSetup failed to setup the generic hid device");
        return oserr;
    }

    // Each report is read from one packet slot. A report that is longer than
    // a packet arrives in several packets, which this driver does not join.
    if (hidDevice->State.ReportLength > hidDevice->PacketSize) {
        WARNING("HID %u: reports of up to %" PRIuIN " bytes are longer than the %" PRIuIN
                "-byte packets of the interrupt endpoint, longer reports are read wrongly",
                hidDevice->Base->Base.Id, hidDevice->State.ReportLength, hidDevice->PacketSize);
    }

    // Reset interrupt ep
    oserr = UsbEndpointReset(&hidDevice->Base->DeviceContext,
            USB_ENDPOINT_ADDRESS(hidDevice->Interrupt->Address));
    if (oserr != OS_EOK) {
        ERROR("HIDDeviceSetup failed to reset endpoint (interrupt)");
        return oserr;
    }

    // A removal can come in while the steps above wait for the device. Do not
    // start a transfer for a device that is gone.
    if (hidDevice->RunState != HID_DEVICE_STARTING) {
        return OS_ECANCELLED;
    }

    // Allocate a ringbuffer for use
    oserr = BufferPoolAllocate(UsbRetrievePool(), HID_INTERRUPT_BUFFER_SIZE, (void**)&hidDevice->Buffer);
    if (oserr != OS_EOK) {
        ERROR("HIDDeviceSetup failed to allocate reusable buffer (interrupt-buffer)");
        return oserr;
    }
    hidDevice->BufferSize = HID_INTERRUPT_BUFFER_SIZE;

    // Subscripe to the usb controller for events
    __SubscribeToController(hidDevice->Base->DeviceContext.controller_driver_id);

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
        ERROR("HIDDeviceSetup failed to install interrupt transfer: %u", oserr);
        return oserr;
    }

    __LogDeviceStart(hidDevice);
    return OS_EOK;
}

// Ends the report transfer on the controller. Returns whether the buffer of the
// transfer may be freed.
static bool
__EndTransfer(
    _In_ HIDDevice_t*            hidDevice,
    _In_ enum DeviceRemoveReason reason)
{
    oserr_t oserr;

    // The transfer was never started, so the controller does not know the
    // buffer.
    if (hidDevice->TransferId == UUID_INVALID) {
        return true;
    }

    switch (reason) {
        case DeviceRemoveGone:
            return true;
        case DeviceRemoveGoneBusNotStopped:
            DEBUG("HID %u: the report buffer is kept, as the USB controller may still write it",
                  hidDevice->Base->Base.Id);
            return false;
        case DeviceRemoveLeaving:
            break;
    }

    // Without a good answer the controller may still write into the buffer.
    // This includes OS_ENOENT, as the xHCI driver also returns it for a transfer
    // whose endpoint it cannot find.
    oserr = UsbTransferDequeuePeriodic(&hidDevice->Base->DeviceContext, hidDevice->TransferId);
    if (oserr != OS_EOK) {
        WARNING("HID %u: ending the report transfer failed (%u), its buffer is not freed",
                hidDevice->Base->Base.Id, oserr);
        return false;
    }
    return true;
}

void
HIDDeviceStop(
    _In_ HIDDevice_t*            hidDevice,
    _In_ enum DeviceRemoveReason reason)
{
    // The setup subscribes to the controller right after it has a buffer. A
    // device that did not get that far has nothing to stop.
    if (hidDevice->Buffer == NULL) {
        return;
    }

    // A buffer that is kept stays allocated in the pool until the driver is
    // unloaded and UsbCleanup releases the whole pool.
    if (__EndTransfer(hidDevice, reason)) {
        BufferPoolFree(UsbRetrievePool(), hidDevice->Buffer);
    }
    hidDevice->Buffer = NULL;
    __UnsubscribeToController(hidDevice->Base->DeviceContext.controller_driver_id);
}

void
HIDDeviceDestroy(
    _In_ HIDDevice_t* hidDevice)
{
    free(hidDevice->Interrupt);
    HIDStateDestroy(&hidDevice->State);
    __FreeDescription(hidDevice->Base);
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

void
HidInterrupt(
    _In_ HIDDevice_t*        hidDevice,
    _In_ enum USBTransferCode transferStatus,
    _In_ size_t              dataIndex)
{
    size_t  length;
    oserr_t oserr;

    if (hidDevice->RunState != HID_DEVICE_READY) {
        TRACE("HidInterrupt HID %u: the device is not ready, code %u is ignored",
              hidDevice->Base->Base.Id, transferStatus);
        return;
    }

    // The USB controller cancels the transfer when the device is pulled. The
    // removal of the device follows.
    if (transferStatus == USBTRANSFERCODE_CANCELLED) {
        TRACE("HidInterrupt HID %u: the report transfer was cancelled", hidDevice->Base->Base.Id);
        return;
    }

    if (transferStatus != USBTRANSFERCODE_SUCCESS) {
        __LogTransferFailure(hidDevice, transferStatus);
        return;
    }

    // The packet's slot holds one report. The HID common library reads the
    // longest report's length, or what is left of the buffer, and logs the
    // first report of the device. A failure here would repeat with every
    // report, so it is only traced.
    if (dataIndex >= hidDevice->BufferSize) {
        TRACE("HidInterrupt slot %" PRIuIN " is outside the buffer", dataIndex);
        return;
    }

    length = hidDevice->BufferSize - dataIndex;
    if (length > hidDevice->State.ReportLength) {
        length = hidDevice->State.ReportLength;
    }
    oserr = HIDStateHandleReport(
        &hidDevice->State,
        (const uint8_t*)hidDevice->Buffer + dataIndex,
        length
    );
    if (oserr != OS_EOK) {
        TRACE("HidInterrupt report at %" PRIuIN " was not handled: %u", dataIndex, oserr);
    }
}

void
HIDDeviceRecoverStall(
    _In_ HIDDevice_t* hidDevice)
{
    uint8_t              endpoint = USB_ENDPOINT_ADDRESS(hidDevice->Interrupt->Address);
    enum USBTransferCode status;
    oserr_t              oserr;

    // The endpoint delivers no more reports until the halt is cleared on both
    // sides.
    status = UsbClearFeature(
        &hidDevice->Base->DeviceContext,
        USBPACKET_DIRECTION_ENDPOINT,
        endpoint,
        USB_FEATURE_HALT
    );
    if (hidDevice->RunState != HID_DEVICE_READY) {
        return;
    }
    if (status != USBTRANSFERCODE_SUCCESS) {
        ERROR("HID %u: clearing the halt of the interrupt endpoint failed with code %u",
              hidDevice->Base->Base.Id, status);
        return;
    }

    oserr = UsbEndpointReset(&hidDevice->Base->DeviceContext, endpoint);
    if (hidDevice->RunState != HID_DEVICE_READY) {
        return;
    }
    if (oserr == OS_EINPROGRESS) {
        // The endpoint is not halted on the controller and its transfer is
        // pending, so there is nothing left to recover. An earlier reset did it.
        return;
    } else if (oserr != OS_EOK) {
        ERROR("HID %u: resetting the interrupt endpoint failed: %u", hidDevice->Base->Base.Id, oserr);
        return;
    }

    oserr = UsbTransferResetPeriodic(
        &hidDevice->Base->DeviceContext,
        hidDevice->TransferId
    );
    if (hidDevice->RunState != HID_DEVICE_READY) {
        return;
    }

    // The xHCI driver starts the transfer again itself once the endpoint is
    // reset, and answers OS_EBUSY here. The other controller drivers wait for
    // this request.
    if (oserr != OS_EOK && oserr != OS_EBUSY) {
        ERROR("HID %u: restarting the interrupt transfer failed: %u", hidDevice->Base->Base.Id, oserr);
    }
}
