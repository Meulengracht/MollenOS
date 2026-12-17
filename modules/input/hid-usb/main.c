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

//#define __TRACE

#include <ddk/utils.h>
#include <errno.h>
#include <ddk/convert.h>
#include <ds/list.h>
#include <os/usched/job.h>
#include <os/device.h>
#include "hid.h"
#include <ioset.h>

#include <ctt_driver_service_server.h>
#include <ctt_input_service_server.h>
#include <ctt_usbhost_service_client.h>
#include <internal/_utils.h>

extern gracht_server_t* __crt_get_module_server(void);

static list_t g_devices = LIST_INIT;

HIDDevice_t*
HIDDeviceGet(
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
    gracht_server_register_protocol(__crt_get_module_server(), &ctt_input_server_protocol);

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
    HIDDeviceDestroy(Element->value);
}

void
OnUnload(void)
{
    list_clear(&g_devices, DestroyElement, NULL);
    UsbCleanup();
}

void
OnRegister(
    _In_ void* context,
    _In_ void* cancellationToken)
{
}

void ctt_driver_register_device_invocation(struct gracht_message* message, const struct sys_device* device)
{
    UsbDevice_t* usbDevice = (UsbDevice_t*)from_sys_device(device);
    HIDDevice_t* hidDevice;

    hidDevice = HIDDeviceCreate(usbDevice);
    if (!hidDevice) {
        ERROR("ctt_driver_register_device_invocation failed to create HID device");
        return;
    }
    list_append(&g_devices, &hidDevice->Header);
}

oserr_t OnUnregister(
    _In_ Device_t* device)
{
    HIDDevice_t* hidDevice = HIDDeviceGet(device->Id);
    if (hidDevice == NULL) {
        return OS_ENOENT;
    }

    list_remove(&g_devices, &hidDevice->Header);
    HIDDeviceDestroy(hidDevice);
    return OS_EOK;
}

void ctt_driver_get_device_protocols_invocation(struct gracht_message* message, const uuid_t deviceId)
{
    ctt_driver_event_device_protocol_single(__crt_get_module_server(), message->client, deviceId,
                                            "input\0\0\0\0\0\0\0\0\0\0",
                                            SERVICE_CTT_INPUT_ID);
}

// The input types of the HID common library as ctt_input types.
static enum ctt_input_type
__InputType(
    _In_ enum HIDInputType type)
{
    switch (type) {
        case HID_INPUT_TYPE_MOUSE:    return CTT_INPUT_TYPE_MOUSE;
        case HID_INPUT_TYPE_JOYSTICK: return CTT_INPUT_TYPE_JOYSTICK;
        case HID_INPUT_TYPE_GAMEPAD:  return CTT_INPUT_TYPE_GAMEPAD;
        case HID_INPUT_TYPE_KEYBOARD: return CTT_INPUT_TYPE_KEYBOARD;
        case HID_INPUT_TYPE_KEYPAD:   return CTT_INPUT_TYPE_KEYPAD;
        default:                      return CTT_INPUT_TYPE_INVALID;
    }
}

void ctt_input_stat_invocation(struct gracht_message* message, const uuid_t deviceId)
{
    enum HIDInputType types[16];
    size_t            count;
    HIDDevice_t*      hidDevice = HIDDeviceGet(deviceId);
    if (!hidDevice || !hidDevice->State.Collection) {
        ctt_input_event_stats_single(__crt_get_module_server(), message->client, deviceId, CTT_INPUT_TYPE_INVALID);
        return;
    }

    // One stats event per top-level collection with an input type.
    count = HIDStateInputTypes(&hidDevice->State, &types[0], SIZEOF_ARRAY(types));
    for (size_t i = 0; i < count; i++) {
        ctt_input_event_stats_single(__crt_get_module_server(), message->client, deviceId,
                                     __InputType(types[i]));
    }
}

static void
__OnTransferStatus(
    _In_ gracht_client_t*                   client,
    _In_ void*                              context,
    _In_ const uuid_t                       transferId,
    _In_ const enum ctt_usb_transfer_status status,
    _In_ const size_t                       dataIndex)
{
    HIDDevice_t* hidDevice = NULL;
    TRACE("__OnTransferStatus(transferId %p, status %u, dataIndex %" PRIuIN ")",
          (void*)transferId, status, dataIndex);

    foreach(element, &g_devices) {
        HIDDevice_t* i = element->value;
        if (i->TransferId == transferId) {
            hidDevice = i;
            break;
        }
    }

    // HidInterrupt also clears a stall of the interrupt endpoint.
    if (hidDevice) {
        HidInterrupt(hidDevice, to_usbcode(status), dataIndex);
    }
}

void ctt_driver_ioctl_invocation(
        _In_ struct gracht_message* message,
        _In_ const uuid_t           deviceId,
        _In_ const unsigned int     request,
        _In_ const uint8_t*         out,
        _In_ const uint32_t         out_count)
{
    HIDDevice_t* device = HIDDeviceGet(deviceId);
    if (device == NULL) {
        ctt_driver_ioctl_response(message, NULL, 0, OS_ENOENT);
        return;
    }

    ctt_driver_ioctl_response(message, NULL, 0, OS_ENOTSUPPORTED);
}
