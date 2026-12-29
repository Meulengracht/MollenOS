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

oserr_t
HubSubscribe(
    _In_ HubDevice_t* hubDevice)
{
    uuid_t                   driverId = hubDevice->Base->DeviceContext.controller_driver_id;
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(driverId);
    int                      foundIndex = -1;

    for (int i = 0; i < 16; i++) {
        if (g_Subscriptions[i].driverId == driverId) {
            g_Subscriptions[i].references++;
            hubDevice->Subscription = driverId;
            return OS_EOK;
        }
        if (foundIndex == -1 && !g_Subscriptions[i].driverId) {
            foundIndex = i;
        }
    }

    if (foundIndex == -1) {
        ERROR("USB hub %u: the driver serves too many USB controller drivers", hubDevice->Base->Base.Id);
        return OS_EOOM;
    }

    if (ctt_usbhost_subscribe(GetGrachtClient(), &msg.base) != 0) {
        ERROR("USB hub %u: the subscription to the events of USB controller driver %u could not be sent",
              hubDevice->Base->Base.Id, driverId);
        return OS_EUNKNOWN;
    }
    g_Subscriptions[foundIndex].driverId   = driverId;
    g_Subscriptions[foundIndex].references = 1;
    hubDevice->Subscription = driverId;
    return OS_EOK;
}

void
HubUnsubscribe(
    _In_ HubDevice_t* hubDevice)
{
    uuid_t                   driverId = hubDevice->Subscription;
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(driverId);

    if (driverId == UUID_INVALID) {
        return;
    }
    hubDevice->Subscription = UUID_INVALID;

    for (int i = 0; i < 16; i++) {
        if (g_Subscriptions[i].driverId == driverId) {
            g_Subscriptions[i].references--;
            if (!g_Subscriptions[i].references) {
                g_Subscriptions[i].driverId = 0;
                if (ctt_usbhost_unsubscribe(GetGrachtClient(), &msg.base) != 0) {
                    WARNING("USB hub %u: the end of the subscription to USB controller driver %u could not be sent",
                            hubDevice->Base->Base.Id, driverId);
                }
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

HubDevice_t*
HubDeviceCreate(
    _In_ UsbDevice_t* usbDevice)
{
    HubDevice_t* hubDevice;
    TRACE("HubDeviceCreate(usbDevice=0x%" PRIxIN ")", usbDevice);

    hubDevice = (HubDevice_t*) malloc(sizeof(HubDevice_t));
    if (!hubDevice) {
        ERROR("HubDeviceCreate no memory for hub %u", usbDevice->Base.Id);
        __FreeDescription(usbDevice);
        return NULL;
    }

    memset(hubDevice, 0, sizeof(HubDevice_t));
    ELEMENT_INIT(&hubDevice->Header, (uintptr_t)usbDevice->Base.Id, hubDevice);
    hubDevice->RunState = HUB_DEVICE_STARTING;
    hubDevice->Subscription = UUID_INVALID;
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
        if (HubIsLeaving(hubDevice)) {
            return;
        }
        if (osStatus != OS_EOK) {
            ERROR("__EnumeratePorts failed to power on port %u", i);
        }
    }

    // Wait for the specified power on delay
    thrd_sleep(&(struct timespec) { .tv_nsec = hubDevice->PowerOnDelay * NSEC_PER_MSEC }, NULL);
    if (HubIsLeaving(hubDevice)) {
        return;
    }

    // Now we iterate through each port again, get the connection status and
    // then send a notification to the usb service that its ready for enumeration
    for (unsigned int i = 1; i <= hubDevice->PortCount; i++) {
        osStatus = HubGetPortStatus(hubDevice, i, &portStatus);
        if (HubIsLeaving(hubDevice)) {
            return;
        }
        if (osStatus != OS_EOK) {
            ERROR("__EnumeratePorts failed to get status for port %u", i);
            continue;
        }

        TRACE("__EnumeratePorts port=%u, status=0x%x, change=0x%x",
              i, portStatus.Status, portStatus.Change);
        if (portStatus.Status & HUB_PORT_STATUS_CONNECTED) {
            if (portStatus.Change & HUB_PORT_CHANGE_CONNECTED) {
                HubPortClearChange(hubDevice, i, HUB_FEATURE_C_PORT_CONNECTION);
                if (HubIsLeaving(hubDevice)) {
                    return;
                }
            }
            UsbEventPort(hubDevice->Base->Base.Id, i);
            if (HubIsLeaving(hubDevice)) {
                return;
            }
        }
    }
}

oserr_t
HubDeviceSetup(
    _In_ HubDevice_t* hubDevice)
{
    oserr_t oserr;
    TRACE("HubDeviceSetup(hubDevice=0x%" PRIxIN ")", hubDevice);

    oserr = __GetDeviceConfiguration(hubDevice);
    if (HubIsLeaving(hubDevice)) {
        return OS_ECANCELLED;
    }
    if (oserr != OS_EOK) {
        ERROR("HubDeviceSetup failed to read the configuration of hub %u: %u", hubDevice->Base->Base.Id, oserr);
        return oserr;
    }

    oserr = __GetHubDescriptor(hubDevice);
    if (HubIsLeaving(hubDevice)) {
        return OS_ECANCELLED;
    }
    if (oserr != OS_EOK) {
        ERROR("HubDeviceSetup failed to read the descriptor of hub %u: %u", hubDevice->Base->Base.Id, oserr);
        return oserr;
    }

    // Make sure we at-least found an interrupt endpoint
    if (!hubDevice->Interrupt) {
        ERROR("HubDeviceSetup HUB endpoint (in, interrupt) did not exist");
        return OS_ENOENT;
    }

    // Reset interrupt ep
    oserr = UsbEndpointReset(&hubDevice->Base->DeviceContext,
                             USB_ENDPOINT_ADDRESS(hubDevice->Interrupt->Address));
    if (HubIsLeaving(hubDevice)) {
        return OS_ECANCELLED;
    }
    if (oserr != OS_EOK) {
        ERROR("HubDeviceSetup failed to reset endpoint (interrupt)");
        return oserr;
    }
    return OS_EOK;
}

oserr_t
HubDeviceStartTransfer(
    _In_ HubDevice_t* hubDevice)
{
    oserr_t oserr;

    // Allocate a ringbuffer for use
    oserr = BufferPoolAllocate(UsbRetrievePool(), 0x100, (void**)&hubDevice->Buffer);
    if (oserr != OS_EOK) {
        ERROR("HubDeviceStartTransfer failed to allocate reusable buffer (interrupt-buffer)");
        hubDevice->Buffer = NULL;
        return oserr;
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
    if (HubIsLeaving(hubDevice)) {
        return OS_ECANCELLED;
    }
    if (oserr != OS_EOK) {
        ERROR("HubDeviceStartTransfer failed to install interrupt transfer: %u", oserr);
        return oserr;
    }

    DEBUG("USB hub %u: usb %04x:%04x %s hub with %u ports",
          hubDevice->Base->Base.Id, hubDevice->Base->Base.VendorId, hubDevice->Base->Base.ProductId,
          hubDevice->Kind == HUB_KIND_SUPERSPEED ? "SuperSpeed" : "USB 2", hubDevice->PortCount);
    return OS_EOK;
}

// Ends the status transfer on the controller. Returns whether the buffer of the
// transfer may be freed.
static bool
__EndTransfer(
    _In_ HubDevice_t*            hubDevice,
    _In_ enum DeviceRemoveReason reason)
{
    oserr_t oserr;

    // The transfer was never started, so the controller does not know the
    // buffer.
    if (hubDevice->TransferId == UUID_INVALID) {
        return true;
    }

    switch (reason) {
        case DeviceRemoveGone:
            return true;
        case DeviceRemoveGoneBusNotStopped:
            DEBUG("USB hub %u: the status buffer is kept, as the USB controller may still write it",
                  hubDevice->Base->Base.Id);
            return false;
        case DeviceRemoveLeaving:
            break;
    }

    oserr = UsbTransferDequeuePeriodic(&hubDevice->Base->DeviceContext, hubDevice->TransferId);
    if (oserr != OS_EOK) {
        WARNING("USB hub %u: ending the status transfer failed (%u), its buffer is not freed",
                hubDevice->Base->Base.Id, oserr);
        return false;
    }
    return true;
}

void
HubDeviceStop(
    _In_ HubDevice_t*            hubDevice,
    _In_ enum DeviceRemoveReason reason)
{
    HubEventsStop(hubDevice);

    // A buffer that is kept stays allocated in the pool until the driver is
    // unloaded and UsbCleanup releases the whole pool.
    if (hubDevice->Buffer != NULL) {
        if (__EndTransfer(hubDevice, reason)) {
            BufferPoolFree(UsbRetrievePool(), hubDevice->Buffer);
        }
        hubDevice->Buffer = NULL;
    }

    // usbd has forgotten a pulled hub before the driver hears of it. In any
    // other case usbd removes the devices behind the hub now. A failure is logged
    // by the call.
    if (reason == DeviceRemoveLeaving && hubDevice->Registration == HUB_REGISTERED) {
        UsbHubUnregister(hubDevice->Base->Base.Id);
        hubDevice->Registration = HUB_NOT_REGISTERED;
    }
}

void
HubDeviceDestroy(
    _In_ HubDevice_t* hubDevice)
{
    free(hubDevice->Interrupt);
    __FreeDescription(hubDevice->Base);
    free(hubDevice);
}

static void __HandleConnectionChange(
    _In_ HubDevice_t* hubDevice,
    _In_ uint8_t      portIndex)
{
    HubPortClearChange(hubDevice, portIndex, HUB_FEATURE_C_PORT_CONNECTION);
    if (HubIsLeaving(hubDevice)) {
        return;
    }
    UsbEventPort(hubDevice->Base->Base.Id, portIndex);
}

// How long a hub or a port cools down after an over-current, before it gets
// power again. Linux waits the same times (hub_event and port_event).
#define __HUB_COOL_DOWN_MS  500
#define __PORT_COOL_DOWN_MS 100

/**
 * @brief Handles the over-current change of the hub itself.
 *
 * The change is cleared once, on every hub. Only a hub that reports
 * over-current for all of its ports together (global mode) needs more. Its
 * ports have lost their power, so the USB stack is told that the devices are
 * gone, and the ports are powered on and scanned again after a pause. A hub
 * in any other mode reports each port on its own (__HandlePortOverCurrentEvent).
 *
 * The handler does not wait for the over-current to end. The hub reports
 * another change when it does.
 */
static void __HandleHubOverCurrentEvent(
    _In_ HubDevice_t* hubDevice)
{
    HubStatus_t hubStatus;
    oserr_t     osStatus;

    if (__IsHubOverCurrentGlobal(hubDevice)) {
        for (unsigned int i = 1; i <= hubDevice->PortCount; i++) {
            osStatus = UsbPortError(hubDevice->Base->Base.Id, (uint8_t)i);
            if (HubIsLeaving(hubDevice)) {
                return;
            }
            if (osStatus != OS_EOK) {
                ERROR("USB hub %u: reporting port %u to the USB stack after an over-current failed: %u",
                      hubDevice->Base->Base.Id, i, osStatus);
            }
        }
    }

    osStatus = HubClearChange(hubDevice, HUB_FEATURE_C_HUB_OVER_CURRENT);
    if (HubIsLeaving(hubDevice)) {
        return;
    }
    if (osStatus != OS_EOK) {
        ERROR("USB hub %u: clearing the over-current change of the hub failed: %u",
              hubDevice->Base->Base.Id, osStatus);
    }
    if (!__IsHubOverCurrentGlobal(hubDevice)) {
        return;
    }

    thrd_sleep(&(struct timespec) { .tv_nsec = __HUB_COOL_DOWN_MS * NSEC_PER_MSEC }, NULL);
    if (HubIsLeaving(hubDevice)) {
        return;
    }
    HubEnumeratePorts(hubDevice);
    if (HubIsLeaving(hubDevice)) {
        return;
    }

    osStatus = HubGetStatus(hubDevice, &hubStatus);
    if (HubIsLeaving(hubDevice)) {
        return;
    }
    if (osStatus != OS_EOK) {
        ERROR("USB hub %u: reading the hub status after an over-current failed: %u",
              hubDevice->Base->Base.Id, osStatus);
        return;
    }
    if (hubStatus.Status & HUB_STATUS_OVERCURRENT_ACTIVE) {
        ERROR("USB hub %u: the over-current of the hub has not ended", hubDevice->Base->Base.Id);
    }
}

static void __EnumerateSinglePort(
    _In_ HubDevice_t* hubDevice,
    _In_ uint8_t      portIndex)
{
    PortStatus_t portStatus;
    oserr_t   osStatus = HubPowerOnPort(hubDevice, portIndex);
    if (HubIsLeaving(hubDevice)) {
        return;
    }
    if (osStatus != OS_EOK) {
        ERROR("__EnumerateSinglePort failed to power on port %u", portIndex);
        return;
    }

    // Wait for the specified power on delay
    thrd_sleep(&(struct timespec) { .tv_nsec = hubDevice->PowerOnDelay * NSEC_PER_MSEC }, NULL);
    if (HubIsLeaving(hubDevice)) {
        return;
    }

    osStatus = HubGetPortStatus(hubDevice, portIndex, &portStatus);
    if (HubIsLeaving(hubDevice)) {
        return;
    }
    if (osStatus != OS_EOK) {
        ERROR("__EnumerateSinglePort failed to get status for port %u", portIndex);
        return;
    }

    TRACE("__EnumerateSinglePort port=%u, status=0x%x, change=0x%x",
          portIndex, portStatus.Status, portStatus.Change);
    if (portStatus.Status & HUB_PORT_STATUS_CONNECTED) {
        if (portStatus.Change & HUB_PORT_CHANGE_CONNECTED) {
            HubPortClearChange(hubDevice, portIndex, HUB_FEATURE_C_PORT_CONNECTION);
            if (HubIsLeaving(hubDevice)) {
                return;
            }
        }
        UsbEventPort(hubDevice->Base->Base.Id, portIndex);
    }
}

/**
 * @brief Handles the over-current change of a port.
 *
 * The change is cleared once, on every hub. The clear is done here, and
 * HubPortChangesToClear leaves the change out. A hub in global mode handles
 * all of its ports together (__HandleHubOverCurrentEvent). On any other hub
 * the port has lost its power, so the USB stack is told that the device is
 * gone, and the port is powered on and scanned again after a pause.
 *
 * The handler does not wait for the over-current to end. The hub reports
 * another change when it does.
 */
static void __HandlePortOverCurrentEvent(
    _In_ HubDevice_t* hubDevice,
    _In_ uint8_t      portIndex)
{
    struct HubPortState portState;
    PortStatus_t        portStatus;
    oserr_t             osStatus;

    if (!__IsHubOverCurrentGlobal(hubDevice)) {
        osStatus = UsbPortError(hubDevice->Base->Base.Id, portIndex);
        if (HubIsLeaving(hubDevice)) {
            return;
        }
        if (osStatus != OS_EOK) {
            ERROR("USB hub %u: reporting the over-current of port %u to the USB stack failed: %u",
                  hubDevice->Base->Base.Id, portIndex, osStatus);
        }
    }

    osStatus = HubPortClearChange(hubDevice, portIndex, HUB_FEATURE_C_PORT_OVER_CURRENT);
    if (HubIsLeaving(hubDevice)) {
        return;
    }
    if (osStatus != OS_EOK) {
        ERROR("USB hub %u: clearing the over-current change of port %u failed: %u",
              hubDevice->Base->Base.Id, portIndex, osStatus);
    }
    if (__IsHubOverCurrentGlobal(hubDevice)) {
        return;
    }

    thrd_sleep(&(struct timespec) { .tv_nsec = __PORT_COOL_DOWN_MS * NSEC_PER_MSEC }, NULL);
    if (HubIsLeaving(hubDevice)) {
        return;
    }
    __EnumerateSinglePort(hubDevice, portIndex);
    if (HubIsLeaving(hubDevice)) {
        return;
    }

    osStatus = HubGetPortStatus(hubDevice, portIndex, &portStatus);
    if (HubIsLeaving(hubDevice)) {
        return;
    }
    if (osStatus != OS_EOK) {
        ERROR("USB hub %u: reading the status of port %u after an over-current failed: %u",
              hubDevice->Base->Base.Id, portIndex, osStatus);
        return;
    }
    HubPortStateDecode(hubDevice->Kind, portStatus.Status, &portState);
    if (portState.OverCurrent) {
        ERROR("USB hub %u: the over-current of port %u has not ended", hubDevice->Base->Base.Id, portIndex);
    }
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
        if (HubIsLeaving(hubDevice)) {
            return;
        }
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
    if (HubIsLeaving(hubDevice)) {
        return;
    }
    if (oserr != OS_EOK) {
        ERROR("USB hub %u: reporting the failed port %u to the USB stack failed: %u",
              hubDevice->Base->Base.Id, portIndex, oserr);
    }

    // HubResetPort picks the warm reset by the state of the link.
    oserr = HubResetPort(hubDevice, portIndex);
    if (HubIsLeaving(hubDevice)) {
        return;
    }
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
        if (HubIsLeaving(hubDevice)) {
            return;
        }
        if (osStatus != OS_EOK) {
            ERROR("HubInterrupt failed to get hub status");
        }
        else {
            if (hubStatus.Change & HUB_CHANGE_LOCAL_POWER) {
                // The hub gained or lost its own power supply. The driver does
                // not use that, but the hub reports the change until it is cleared.
                osStatus = HubClearChange(hubDevice, HUB_FEATURE_C_HUB_LOCAL_POWER);
                if (HubIsLeaving(hubDevice)) {
                    return;
                }
                if (osStatus != OS_EOK) {
                    ERROR("USB hub %u: clearing the local power change failed: %u",
                          hubDevice->Base->Base.Id, osStatus);
                }
            }
            if (hubStatus.Change & HUB_CHANGE_OVERCURRENT) {
                __HandleHubOverCurrentEvent(hubDevice);
                if (HubIsLeaving(hubDevice)) {
                    return;
                }
            }
        }
    }

    // We also have to iterate all other bits in the change bitmap to make sure
    // we do detect all change events
    for (uint8_t i = 1; i <= hubDevice->PortCount; i++) {
        if (changeMap[i / 8] & (1 << (i % 8))) {
            oserr_t osStatus = HubGetPortStatus(hubDevice, i, &portStatus);
            if (HubIsLeaving(hubDevice)) {
                return;
            }
            if (osStatus != OS_EOK) {
                ERROR("HubInterrupt failed to get port %u status", i);
                continue;
            }

            if (portStatus.Change & HUB_PORT_CHANGE_CONNECTED) {
                __HandleConnectionChange(hubDevice, i);
                if (HubIsLeaving(hubDevice)) {
                    return;
                }
            }
            if (portStatus.Change & HUB_PORT_CHANGE_OVERCURRENT) {
                __HandlePortOverCurrentEvent(hubDevice, i);
                if (HubIsLeaving(hubDevice)) {
                    return;
                }
            }

            // The other changes only have to be cleared. Which bits a hub
            // has depends on its kind.
            __ClearPortChanges(hubDevice, i, portStatus.Change);
            if (HubIsLeaving(hubDevice)) {
                return;
            }
            if (hubDevice->Kind != HUB_KIND_SUPERSPEED) {
                continue;
            }

            if (portStatus.Change & HUB_SS_PORT_CHANGE_CONFIG_ERROR) {
                __ReportConfigError(hubDevice, i);
            }
            HubPortStateDecode(hubDevice->Kind, portStatus.Status, &portState);
            if (HubPortNeedsWarmReset(hubDevice->Kind, &portState)) {
                __RecoverLink(hubDevice, i);
                if (HubIsLeaving(hubDevice)) {
                    return;
                }
            }
        }
    }
}
