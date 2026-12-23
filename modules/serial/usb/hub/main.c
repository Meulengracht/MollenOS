/**
 * MollenOS
 *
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
 *
 *
 * Usb Hub Device Driver
 */

//#define __TRACE

#include <ddk/utils.h>
#include <errno.h>
#include <ddk/convert.h>
#include <ds/list.h>
#include <ioset.h>
#include <os/usched/job.h>
#include <os/device.h>
#include "hub.h"

#include <ctt_driver_service_server.h>
#include <ctt_usbhub_service_server.h>
#include <ctt_usbhost_service_client.h>
#include <internal/_utils.h>

extern gracht_server_t* __crt_get_module_server(void);

static list_t g_devices = LIST_INIT;

HubDevice_t*
HubDeviceGet(
        _In_ uuid_t deviceId)
{
    return list_find_value(&g_devices, (void*)(uintptr_t)deviceId);
}

oserr_t OnEvent(struct ioset_event* event)
{
    return OS_ENOTSUPPORTED;
}

static void
__OnTransferStatus(
    _In_ gracht_client_t*                   client,
    _In_ void*                              context,
    _In_ const uuid_t                       transferId,
    _In_ const enum ctt_usb_transfer_status status,
    _In_ const size_t                       dataIndex);

// The results of the interrupt transfers this driver queues on the USB host
// controller driver.
static const struct ctt_usbhost_client_events g_usbhostEvents = {
    .transfer_status = __OnTransferStatus
};

oserr_t OnLoad(void)
{
    // Register supported server protocols
    gracht_server_register_protocol(__crt_get_module_server(), &ctt_driver_server_protocol);
    gracht_server_register_protocol(__crt_get_module_server(), &ctt_usbhub_server_protocol);

    // register supported client protocols
    if (ctt_usbhost_client_register(GetGrachtClient(), &g_usbhostEvents)) {
        ERROR("OnLoad: registering the usbhost events failed: %i", errno);
        return OS_EUNKNOWN;
    }

    return UsbInitialize();
}

static void
DestroyElement(
        _In_ element_t* Element,
        _In_ void*      Context)
{
    HubDeviceDestroy(Element->value);
}

void
OnUnload(void)
{
    list_clear(&g_devices, DestroyElement, NULL);
    UsbCleanup();
}

void ctt_driver_register_device_invocation(struct gracht_message* message, const struct sys_device* sysDevice)
{
    UsbDevice_t* usbDevice = (UsbDevice_t*)from_sys_device(sysDevice);
    HubDevice_t* hubDevice;

    hubDevice = HubDeviceCreate(usbDevice);
    if (!hubDevice) {
        ERROR("ctt_driver_register_device_invocation failed to create hub device");
        return;
    }
    
    list_append(&g_devices, &hubDevice->Header);

    // Port notifications can immediately cause rpc events, so we start
    // listening for events
    HubEventsStart(hubDevice);
}

oserr_t OnUnregister(
    _In_ Device_t* device)
{
    HubDevice_t* hubDevice = HubDeviceGet(device->Id);
    if (hubDevice == NULL) {
        return OS_ENOENT;
    }

    list_remove(&g_devices, &hubDevice->Header);
    HubDeviceDestroy(hubDevice);
    return OS_EOK;
}

void ctt_driver_get_device_protocols_invocation(struct gracht_message* message, const uuid_t deviceId)
{
    ctt_driver_event_device_protocol_single(__crt_get_module_server(), message->client, deviceId,
                                            "usbhub\0\0\0\0\0\0\0\0\0\0",
                                            SERVICE_CTT_USBHUB_ID);
}

static void
__OnTransferStatus(
    _In_ gracht_client_t*                   client,
    _In_ void*                              context,
    _In_ const uuid_t                       transferId,
    _In_ const enum ctt_usb_transfer_status status,
    _In_ const size_t                       dataIndex)
{
    HubDevice_t* hubDevice = NULL;
    TRACE("__OnTransferStatus(transferId %p, status %u, dataIndex %" PRIuIN ")",
          (void*)transferId, status, dataIndex);

    foreach(element, &g_devices) {
        HubDevice_t* i = element->value;
        if (i->TransferId == transferId) {
            hubDevice = i;
            break;
        }
    }

    if (hubDevice) {
        HubEventsQueue(hubDevice, status == CTT_USB_TRANSFER_STATUS_STALL, dataIndex);
    }
}

// Describes a port for the USB stack. The status word is read by the kind of
// the hub: bit 9 of it means "low speed" on a USB 2 hub and "has power" on a
// SuperSpeed hub.
static inline void __PortStatusToDescriptor(
        _In_ HubDevice_t*         hubDevice,
        _In_ PortStatus_t*        portStatus,
        _In_ USBPortDescriptor_t* descriptor)
{
    struct HubPortState state;

    HubPortStateDecode(hubDevice->Kind, portStatus->Status, &state);
    descriptor->Connected = state.Connected ? 1 : 0;
    descriptor->Enabled   = state.Enabled ? 1 : 0;
    descriptor->Speed     = state.Speed;
}

void ctt_usbhub_query_port_invocation(struct gracht_message* message, const uuid_t deviceId, const uint8_t portId)
{
    USBPortDescriptor_t portDescriptor = {0 };
    HubDevice_t*          hubDevice;
    PortStatus_t          portStatus;
    oserr_t            osStatus;

    hubDevice = HubDeviceGet(deviceId);
    if (!hubDevice) {
        osStatus = OS_EINVALPARAMS;
        goto respond;
    }

    osStatus = HubGetPortStatus(hubDevice, portId, &portStatus);
    __PortStatusToDescriptor(hubDevice, &portStatus, &portDescriptor);
respond:
    ctt_usbhub_query_port_response(message, osStatus, (uint8_t*)&portDescriptor, sizeof(USBPortDescriptor_t));
}

void ctt_usbhub_reset_port_invocation(struct gracht_message* message, const uuid_t deviceId, const uint8_t portId)
{
    USBPortDescriptor_t portDescriptor = {0 };
    HubDevice_t*          hubDevice;
    PortStatus_t          portStatus;
    oserr_t            osStatus;

    hubDevice = HubDeviceGet(deviceId);
    if (!hubDevice) {
        osStatus = OS_EINVALPARAMS;
        goto respond;
    }

    osStatus = HubResetPort(hubDevice, portId);
    if (osStatus != OS_EOK) {
        goto respond;
    }

    osStatus = HubGetPortStatus(hubDevice, portId, &portStatus);
    __PortStatusToDescriptor(hubDevice, &portStatus, &portDescriptor);
respond:
    ctt_usbhub_reset_port_response(message, osStatus, (uint8_t*)&portDescriptor, sizeof(USBPortDescriptor_t));
}

void ctt_driver_ioctl_invocation(
        _In_ struct gracht_message* message,
        _In_ const uuid_t           deviceId,
        _In_ const unsigned int     request,
        _In_ const uint8_t*         out,
        _In_ const uint32_t         out_count)
{
    HubDevice_t* device = HubDeviceGet(deviceId);
    if (device == NULL) {
        ctt_driver_ioctl_response(message, NULL, 0, OS_ENOENT);
        return;
    }

    ctt_driver_ioctl_response(message, NULL, 0, OS_ENOTSUPPORTED);
}

void
ctt_usbhub_disable_port_invocation(
    struct gracht_message* message,
    const uuid_t           deviceId,
    const uint8_t          portId)
{
    HubDevice_t*        hub = HubDeviceGet(deviceId);
    PortStatus_t        portStatus;
    USBPortDescriptor_t descriptor = { 0 };
    oserr_t             status = OS_ENOENT;

    if (hub != NULL) {
        // The port must be disabled before usbd can use the default address
        // again. If this fails, usbd handles recovery. A USB 2 port shows
        // that it is disabled in its status. A SuperSpeed port is suspended
        // and stays enabled, so there is nothing to read back.
        status = HubDisablePort(hub, portId);
        if (status == OS_EOK && hub->Kind != HUB_KIND_SUPERSPEED) {
            status = HubGetPortStatus(hub, portId, &portStatus);
            if (status == OS_EOK) {
                __PortStatusToDescriptor(hub, &portStatus, &descriptor);
                if (descriptor.Enabled) {
                    status = OS_EBUSY;
                }
            }
        }
    }
    ctt_usbhub_disable_port_response(message, status);
}
