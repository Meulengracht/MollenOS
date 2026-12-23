/**
 * Copyright 2021, Philip Meulengracht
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
 */

#define __TRACE
#define __need_minmax
#include <ddk/utils.h>
#include "hub.h"
#include <internal/_utils.h>
#include <stdlib.h>
#include <threads.h>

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
            return;
        }
        if (foundIndex == -1 && !g_Subscriptions[i].driverId) {
            foundIndex = i;
        }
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

    // Verify class is HUB
    if (interface->base.Class != USB_CLASS_HUB) {
        ERROR("__IsSupportedInterface interface->class 0x%x != 0x%x",
              interface->base.Class, USB_CLASS_HUB);
        return 0;
    }
    return 1;
}

static inline void __GetDeviceProtocol(
    _In_ HubDevice_t*                    hubDevice,
    _In_ usb_device_interface_setting_t* interface)
{
    TRACE("__GetDeviceProtocol(hubDevice=0x%" PRIxIN ", interface=0x%" PRIxIN ")",
          hubDevice, interface);

    TRACE("interface->Protocol=%u, interface->Class=%u, interface->Subclass=%u",
          interface->base.Protocol, interface->base.Class, interface->base.Subclass);
    TRACE("interface->AlternativeSetting=%u, interface->NumInterface=%u, interface->NumEndpoints=%u",
          interface->base.AlternativeSetting, interface->base.NumInterface, interface->base.NumEndpoints);

    hubDevice->InterfaceId = interface->base.NumInterface;
}

static oserr_t __GetDeviceConfiguration(
    _In_ HubDevice_t* hubDevice)
{
    usb_device_configuration_t configuration;
    enum USBTransferCode        status;
    int                        i, j;
    TRACE("__GetDeviceConfiguration(hubDevice=0x%" PRIxIN ")", hubDevice);

    status = UsbGetActiveConfigDescriptor(&hubDevice->Base->DeviceContext, &configuration);
    if (status != USBTRANSFERCODE_SUCCESS) {
        return OS_EDEVFAULT;
    }

    TRACE("configuration.ConfigurationValue=%u, configuration.Attributes=%u, configuration.NumInterfaces=%u",
          configuration.base.ConfigurationValue, configuration.base.Attributes,
          configuration.base.NumInterfaces);

    // TODO: support interface settings
    for (i = 0; i < configuration.base.NumInterfaces; i++) {
        usb_device_interface_setting_t* interface = &configuration.interfaces[i].settings[0];
        if (__IsSupportedInterface(interface)) {
            for (j = 0; j < interface->base.NumEndpoints; j++) {
                usb_endpoint_descriptor_t* endpoint = &interface->endpoints[j];
                if (USB_ENDPOINT_TYPE(endpoint) == USB_ENDPOINT_INTERRUPT) {
                    hubDevice->Interrupt = memdup(endpoint, sizeof(usb_endpoint_descriptor_t));
                    TRACE("endpoint->Address=%x, endpoint->Attributes=%x, endpoint->Interval=%x",
                          endpoint->Address, endpoint->Attributes, endpoint->Interval);
                    TRACE("endpoint->MaxPacketSize=%x, endpoint->Refresh=%x, endpoint->SyncAddress=%x",
                          endpoint->MaxPacketSize, endpoint->Refresh, endpoint->SyncAddress);
                }
            }
            __GetDeviceProtocol(hubDevice, interface);
            break;
        }
    }

    UsbFreeConfigDescriptor(&configuration);
    return OS_EOK;
}

static oserr_t __GetSuperSpeedHubDescriptor(
    _In_ HubDevice_t* hubDevice)
{
    enum USBTransferCode     transferStatus;
    UsbHubSuperDescriptor_t descriptor;
    TRACE("__GetSuperSpeedHubDescriptor(hubDevice=0x%" PRIxIN ")", hubDevice);

    transferStatus = UsbExecutePacket(&hubDevice->Base->DeviceContext,
                                      USBPACKET_DIRECTION_IN | USBPACKET_DIRECTION_CLASS,
                              USBPACKET_TYPE_GET_DESC, 0, DESCRIPTOR_TYPE_HUB_SUPERSPEED,
                              0, 8, &descriptor);
    if (transferStatus != USBTRANSFERCODE_SUCCESS) {
        return OS_EDEVFAULT;
    }

    // A packet to a SuperSpeed device names each port on its way with four
    // bits, so a hub with more ports cannot be routed through.
    if (descriptor.NumberOfPorts > HUB_SS_PORTS_MAX) {
        ERROR("USB hub %u: a SuperSpeed hub with %u ports is not supported, the most is %u",
              hubDevice->Base->Base.Id, descriptor.NumberOfPorts, HUB_SS_PORTS_MAX);
        return OS_ENOTSUPPORTED;
    }

    // Calculate descriptor length
    hubDevice->DescriptorLength = 10 + DIVUP(descriptor.NumberOfPorts, 8);
    hubDevice->PortCount = descriptor.NumberOfPorts;
    hubDevice->PowerOnDelay = MAX(50, descriptor.PowerOnDelay * 2U);
    hubDevice->HubCharacteristics = descriptor.HubCharacteristics;
    return OS_EOK;
}

static oserr_t __GetHubDescriptor(
    _In_ HubDevice_t* hubDevice)
{
    enum USBTransferCode transferStatus;
    UsbHubDescriptor_t  descriptor;
    TRACE("__GetHubDescriptor(hubDevice=0x%" PRIxIN ")", hubDevice);

    if (hubDevice->Base->DeviceContext.speed >= USBSPEED_SUPER) {
        return __GetSuperSpeedHubDescriptor(hubDevice);
    }

    transferStatus = UsbExecutePacket(&hubDevice->Base->DeviceContext,
                                      USBPACKET_DIRECTION_IN | USBPACKET_DIRECTION_CLASS,
                                      USBPACKET_TYPE_GET_DESC, 0, DESCRIPTOR_TYPE_HUB,
                                      0, 8, &descriptor);
    if (transferStatus != USBTRANSFERCODE_SUCCESS) {
        return OS_EDEVFAULT;
    }

    // Calculate descriptor length
    hubDevice->DescriptorLength = 8 + DIVUP(descriptor.NumberOfPorts, 8);
    hubDevice->PortCount = descriptor.NumberOfPorts;
    hubDevice->PowerOnDelay = MAX(50, descriptor.PowerOnDelay * 2U);
    hubDevice->HubCharacteristics = descriptor.HubCharacteristics;
    return OS_EOK;
}

static HubDevice_t* __CreateHubDevice(
    _In_ UsbDevice_t* usbDevice)
{
    HubDevice_t* hubDevice;
    TRACE("__CreateHubDevice(usbDevice=0x%" PRIxIN ")", usbDevice);

    hubDevice = (HubDevice_t*) malloc(sizeof(HubDevice_t));
    if (!hubDevice) {
        ERROR("__CreateHubDevice hubDevice is null");
        return NULL;
    }

    memset(hubDevice, 0, sizeof(HubDevice_t));
    ELEMENT_INIT(&hubDevice->Header, (uintptr_t)usbDevice->Base.Id, hubDevice);
    hubDevice->TransferId = UUID_INVALID;
    hubDevice->Events.Job = UUID_INVALID;
    hubDevice->Base = usbDevice;
    hubDevice->Kind = usbDevice->DeviceContext.speed >= USBSPEED_SUPER ?
            HUB_KIND_SUPERSPEED : HUB_KIND_USB2;
    return hubDevice;
}

void
HubEnumeratePorts(
    _In_ HubDevice_t* hubDevice)
{
    oserr_t      osStatus;
    PortStatus_t portStatus;
    TRACE("__EnumeratePorts(hubDevice=0x%" PRIxIN ")", hubDevice);

    // Send PORT_POWER to every port, including hubs with ganged power switching.
    // A shared power supply does not replace each port's logical power request.
    for (unsigned int i = 1; i <= hubDevice->PortCount; i++) {
        osStatus = HubPowerOnPort(hubDevice, i);
        if (osStatus != OS_EOK) {
            ERROR("__EnumeratePorts failed to power on port %u", i);
        }
    }

    // Wait for the specified power on delay
    thrd_sleep(&(struct timespec) { .tv_nsec = hubDevice->PowerOnDelay * NSEC_PER_MSEC }, NULL);

    // Now we iterate through each port again, get the connection status and
    // then send a notification to the usb service that its ready for enumeration
    for (unsigned int i = 1; i <= hubDevice->PortCount; i++) {
        osStatus = HubGetPortStatus(hubDevice, i, &portStatus);
        if (osStatus != OS_EOK) {
            ERROR("__EnumeratePorts failed to get status for port %u", i);
            continue;
        }

        TRACE("__EnumeratePorts port=%u, status=0x%x, change=0x%x",
              i, portStatus.Status, portStatus.Change);
        if (portStatus.Status & HUB_PORT_STATUS_CONNECTED) {
            if (portStatus.Change & HUB_PORT_CHANGE_CONNECTED) {
                HubPortClearChange(hubDevice, i, HUB_FEATURE_C_PORT_CONNECTION);
            }
            UsbEventPort(hubDevice->Base->Base.Id, i);
        }
    }
}

HubDevice_t*
HubDeviceCreate(
    _In_ UsbDevice_t* usbDevice)
{
    HubDevice_t*         hubDevice;
    uint8_t              interruptEpAddress;
    enum USBTransferCode transferStatus;
    oserr_t              oserr;

    TRACE("HubDeviceCreate(usbDevice=0x%" PRIxIN ")", usbDevice);

    hubDevice = __CreateHubDevice(usbDevice);
    if (!hubDevice) {
        return NULL;
    }

    oserr = __GetDeviceConfiguration(hubDevice);
    if (oserr != OS_EOK) {
        goto error_exit;
    }

    oserr = __GetHubDescriptor(hubDevice);
    if (oserr != OS_EOK) {
        goto error_exit;
    }

    // Make sure we at-least found an interrupt endpoint
    if (!hubDevice->Interrupt) {
        ERROR("HubDeviceCreate HUB endpoint (in, interrupt) did not exist");
        goto error_exit;
    }

    // Reset interrupt ep
    interruptEpAddress = USB_ENDPOINT_ADDRESS(hubDevice->Interrupt->Address);
    if (UsbEndpointReset(&hubDevice->Base->DeviceContext, interruptEpAddress) != OS_EOK) {
        ERROR("HubDeviceCreate failed to reset endpoint (interrupt)");
        goto error_exit;
    }

    // Allocate a ringbuffer for use
    if (BufferPoolAllocate(UsbRetrievePool(), 0x100, (void**)&hubDevice->Buffer) != OS_EOK) {
        ERROR("HubDeviceCreate failed to allocate reusable buffer (interrupt-buffer)");
        goto error_exit;
    }

    // Subscripe to the usb controller for events
    __SubscribeToController(usbDevice->DeviceContext.controller_driver_id);

    // Register us with the usb stack before enumerating ports
    oserr = UsbHubRegister(hubDevice->Base, (int)hubDevice->PortCount,
                           hubDevice->HubCharacteristics);
    if (oserr != OS_EOK) {
        ERROR("HubDeviceCreate failed to register hub with usb stack");
        goto error_exit;
    }

    // Install interrupt pipe
    UsbTransferInitialize(
            &hubDevice->Transfer,
            &hubDevice->Base->DeviceContext,
            hubDevice->Interrupt,
            USBTRANSFER_TYPE_INTERRUPT,
            USBTRANSFER_DIRECTION_IN,
            0,
            BufferPoolHandle(UsbRetrievePool()),
            BufferPoolOffset(UsbRetrievePool(), hubDevice->Buffer),
            0x100
    );

    oserr = UsbTransferQueuePeriodic(&hubDevice->Base->DeviceContext, &hubDevice->Transfer, &hubDevice->TransferId);
    if (oserr != OS_EOK) {
        ERROR("HubDeviceCreate failed to install interrupt transfer: %u", oserr);
        goto error_exit;
    }

    DEBUG("USB hub %u: usb %04x:%04x %s hub with %u ports",
          usbDevice->Base.Id, usbDevice->Base.VendorId, usbDevice->Base.ProductId,
          hubDevice->Kind == HUB_KIND_SUPERSPEED ? "SuperSpeed" : "USB 2", hubDevice->PortCount);
    return hubDevice;

error_exit:
    if (hubDevice != NULL) {
        HubDeviceDestroy(hubDevice);
    }
    return NULL;
}

void
HubDeviceDestroy(
    _In_ HubDevice_t* hubDevice)
{
    HubEventsStop(hubDevice);

    // Destroy the interrupt channel
    if (hubDevice->TransferId != UUID_INVALID) {
        UsbTransferDequeuePeriodic(&hubDevice->Base->DeviceContext, hubDevice->TransferId);
    }

    // unregister all ports
    UsbHubUnregister(hubDevice->Base->Base.Id);

    __UnsubscribeToController(hubDevice->Base->DeviceContext.controller_driver_id);

    if (hubDevice->Buffer != NULL) {
        BufferPoolFree(UsbRetrievePool(), hubDevice->Buffer);
    }
    free(hubDevice->Base);
    free(hubDevice);
}

static void __HandleConnectionChange(
    _In_ HubDevice_t* hubDevice,
    _In_ uint8_t      portIndex)
{
    HubPortClearChange(hubDevice, portIndex, HUB_FEATURE_C_PORT_CONNECTION);
    UsbEventPort(hubDevice->Base->Base.Id, portIndex);
}

static void __HandleHubOverCurrentEvent(
    _In_ HubDevice_t* hubDevice)
{
    // unregister all devices
    for (uint8_t i = 1; i <= hubDevice->PortCount; i++) {
        UsbPortError(hubDevice->Base->Base.Id, i);
    }

    // we have to wait for the overcurrent status bit to clear
    while (1) {
        HubStatus_t hubStatus;
        oserr_t  osStatus = HubGetStatus(hubDevice, &hubStatus);
        if (osStatus != OS_EOK) {
            ERROR("__HandleHubOverCurrentEvent failed to get hub status");
            return;
        }

        if (!(hubStatus.Status & HUB_STATUS_OVERCURRENT_ACTIVE)) {
            osStatus = HubClearChange(hubDevice, HUB_CHANGE_OVERCURRENT);
            if (osStatus != OS_EOK) {
                ERROR("__HandleHubOverCurrentEvent failed to clear overcurrent change");
            }
            break;
        }
    }

    HubEnumeratePorts(hubDevice);
}

static void __EnumerateSinglePort(
    _In_ HubDevice_t* hubDevice,
    _In_ uint8_t      portIndex)
{
    PortStatus_t portStatus;
    oserr_t   osStatus = HubPowerOnPort(hubDevice, portIndex);
    if (osStatus != OS_EOK) {
        ERROR("__EnumerateSinglePort failed to power on port %u", portIndex);
        return;
    }

    // Wait for the specified power on delay
    thrd_sleep(&(struct timespec) { .tv_nsec = hubDevice->PowerOnDelay * NSEC_PER_MSEC }, NULL);

    osStatus = HubGetPortStatus(hubDevice, portIndex, &portStatus);
    if (osStatus != OS_EOK) {
        ERROR("__EnumerateSinglePort failed to get status for port %u", portIndex);
        return;
    }

    TRACE("__EnumerateSinglePort port=%u, status=0x%x, change=0x%x",
          portIndex, portStatus.Status, portStatus.Change);
    if (portStatus.Status & HUB_PORT_STATUS_CONNECTED) {
        if (portStatus.Change & HUB_PORT_CHANGE_CONNECTED) {
            HubPortClearChange(hubDevice, portIndex, HUB_FEATURE_C_PORT_CONNECTION);
        }
        UsbEventPort(hubDevice->Base->Base.Id, portIndex);
    }
}

static void __HandlePortOverCurrentEvent(
    _In_ HubDevice_t* hubDevice,
    _In_ uint8_t      portIndex)
{
    UsbPortError(hubDevice->Base->Base.Id, portIndex);

    // we have to wait for the overcurrent status bit to clear
    while (1) {
        PortStatus_t portStatus;
        oserr_t   osStatus = HubGetPortStatus(hubDevice, portIndex, &portStatus);
        if (osStatus != OS_EOK) {
            ERROR("__HandlePortOverCurrentEvent failed to get hub status");
            return;
        }

        if (!(portStatus.Status & HUB_STATUS_OVERCURRENT_ACTIVE)) {
            osStatus = HubPortClearChange(hubDevice, portIndex, HUB_PORT_CHANGE_OVERCURRENT);
            if (osStatus != OS_EOK) {
                ERROR("__HandlePortOverCurrentEvent failed to clear overcurrent change");
            }
            break;
        }
    }
    __EnumerateSinglePort(hubDevice, portIndex);
}

// Clears the change bits of a port that need no handling of their own. A
// hub reports a change until it is cleared, so one that is left set would
// make the status endpoint answer every poll.
static void
__ClearPortChanges(
    _In_ HubDevice_t* hubDevice,
    _In_ uint8_t      portIndex,
    _In_ uint16_t     change)
{
    uint8_t      features[HUB_PORT_CHANGE_FEATURES_MAX];
    unsigned int count = HubPortChangesToClear(hubDevice->Kind, change, &features[0]);
    oserr_t      oserr;

    for (unsigned int i = 0; i < count; i++) {
        oserr = HubPortClearChange(hubDevice, portIndex, features[i]);
        if (oserr != OS_EOK) {
            ERROR("USB hub %u: clearing change feature %u of port %u failed: %u",
                  hubDevice->Base->Base.Id, features[i], portIndex, oserr);
        }
    }
}

// The link partners of a SuperSpeed port could not agree on a configuration.
// The hub has given the link up. This is logged once per port.
static void
__ReportConfigError(
    _In_ HubDevice_t* hubDevice,
    _In_ uint8_t      portIndex)
{
    uint16_t bit = (uint16_t)(1U << (portIndex % 16));

    if (!(hubDevice->ConfigErrorsLogged & bit)) {
        hubDevice->ConfigErrorsLogged |= bit;
        WARNING("USB hub %u: the link of port %u could not be set up (config error), "
                "later ones on this port are not logged", hubDevice->Base->Base.Id, portIndex);
    }
}

/**
 * @brief Handles a SuperSpeed port whose link failed while it was in use
 * (SS.Inactive or Compliance Mode).
 *
 * The device on the port no longer answers, so the USB stack is told that it
 * is gone. A warm reset then sets the link up again. If a device is there
 * afterwards, the USB stack enumerates it through a normal port event. Linux
 * handles such a port the same way (port_event).
 */
static void
__RecoverLink(
    _In_ HubDevice_t* hubDevice,
    _In_ uint8_t      portIndex)
{
    oserr_t oserr;

    WARNING("USB hub %u: the link of port %u failed, its device is removed and the port gets a warm reset",
            hubDevice->Base->Base.Id, portIndex);
    oserr = UsbPortError(hubDevice->Base->Base.Id, portIndex);
    if (oserr != OS_EOK) {
        ERROR("USB hub %u: reporting the failed port %u to the USB stack failed: %u",
              hubDevice->Base->Base.Id, portIndex, oserr);
    }

    // HubResetPort picks the warm reset by the state of the link.
    oserr = HubResetPort(hubDevice, portIndex);
    if (oserr == OS_ENOENT) {
        // The port is empty now. A new device shows as a connection change.
        return;
    }
    if (oserr != OS_EOK) {
        ERROR("USB hub %u: the warm reset of port %u failed: %u", hubDevice->Base->Base.Id, portIndex, oserr);
        return;
    }

    oserr = UsbEventPort(hubDevice->Base->Base.Id, portIndex);
    if (oserr != OS_EOK) {
        ERROR("USB hub %u: reporting port %u to the USB stack after its warm reset failed: %u",
              hubDevice->Base->Base.Id, portIndex, oserr);
    }
}

void
HubInterrupt(
    _In_ HubDevice_t*   hubDevice,
    _In_ const uint8_t* changeMap)
{
    struct HubPortState portState;
    PortStatus_t        portStatus;
    TRACE("HubInterrupt(hubDevice=0x%" PRIxIN ")", hubDevice);

    // If the first bit is set - there was an hub event
    if (changeMap[0] & 0x1) {
        HubStatus_t hubStatus;
        oserr_t  osStatus = HubGetStatus(hubDevice, &hubStatus);
        if (osStatus != OS_EOK) {
            ERROR("HubInterrupt failed to get hub status");
        }
        else {
            if (hubStatus.Change & HUB_CHANGE_LOCAL_POWER) {
                // change to local power source
            }
            if (hubStatus.Change & HUB_CHANGE_OVERCURRENT) {
                if (__IsHubOverCurrentGlobal(hubDevice)) {
                    __HandleHubOverCurrentEvent(hubDevice);
                }
            }
        }
    }

    // We also have to iterate all other bits in the change bitmap to make sure
    // we do detect all change events
    for (uint8_t i = 1; i <= hubDevice->PortCount; i++) {
        if (changeMap[i / 8] & (1 << (i % 8))) {
            oserr_t osStatus = HubGetPortStatus(hubDevice, i, &portStatus);
            if (osStatus != OS_EOK) {
                ERROR("HubInterrupt failed to get port %u status", i);
                continue;
            }

            if (portStatus.Change & HUB_PORT_CHANGE_CONNECTED) {
                __HandleConnectionChange(hubDevice, i);
            }
            if (portStatus.Change & HUB_PORT_CHANGE_OVERCURRENT) {
                if (!__IsHubOverCurrentGlobal(hubDevice)) {
                    __HandlePortOverCurrentEvent(hubDevice, i);
                }
            }

            // The other changes only have to be cleared. Which bits a hub
            // has depends on its kind.
            __ClearPortChanges(hubDevice, i, portStatus.Change);
            if (hubDevice->Kind != HUB_KIND_SUPERSPEED) {
                continue;
            }

            if (portStatus.Change & HUB_SS_PORT_CHANGE_CONFIG_ERROR) {
                __ReportConfigError(hubDevice, i);
            }
            HubPortStateDecode(hubDevice->Kind, portStatus.Status, &portState);
            if (HubPortNeedsWarmReset(hubDevice->Kind, &portState)) {
                __RecoverLink(hubDevice, i);
            }
        }
    }
}
