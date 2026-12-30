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
 */

#include <ddk/service/service.h>
#include <ddk/devices/usb.h>
#include <usb/usb.h>
#include <ddk/convert/device.h>
#include <gracht/link/vali.h>
#include <os/syslog.h>
#include <errno.h>
#include <internal/_utils.h>
#include <signal.h>
#include <sys_usb_service_client.h>

// How long a hub driver waits for usbd to register its hub. usbd runs its
// commands one at a time, so the wait covers the commands ahead of this one,
// and the removal of a device alone can take 20 seconds (USB_DETACH_TIMEOUT_MS
// in libusb). After that usbd waits up to 5 seconds for the controller driver,
// and up to 5 seconds more for the hub to take its depth. This is why the
// limit is longer than the other limits for USB requests.
#define USB_HUB_REGISTER_TIMEOUT_MS 30000

extern int __crt_get_server_iod(void);

oserr_t
UsbControllerRegister(
    _In_ Device_t*              device,
    _In_ enum USBControllerKind type,
    _In_ int                    portCount)
{
    struct vali_link_message msg          = VALI_MSG_INIT_HANDLE(OSServiceGetUsb());
    uuid_t                   serverHandle = GetNativeHandle(__crt_get_server_iod());
    struct sys_device        protoDevice;
    oserr_t                  oserr;
    int                      status;

    oserr = to_sys_device(device, &protoDevice);
    if (oserr != OS_EOK) {
        ERROR("UsbControllerRegister: device description could not be converted: %u", oserr);
        return oserr;
    }

    status = sys_usb_register_controller(
        GetGrachtClient(), &msg.base,
        serverHandle,
        &protoDevice,
        (int)type,
        (int)portCount
    );
    sys_device_destroy(&protoDevice);
    if (status != 0) {
        ERROR("UsbControllerRegister: device %u send failed: %i", device->Id, status);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

void
UsbControllerUnregister(
    _In_ uuid_t deviceID)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(OSServiceGetUsb());
    int                      status;

    status = sys_usb_unregister_controller(
        GetGrachtClient(), &msg.base,
        deviceID
    );
    if (status != 0) {
        // This function cannot return an error, so a lost connection to the
        // USB service is reported to the driver as a broken pipe.
        ERROR("UsbControllerUnregister: device %u send failed: %i", deviceID, status);
        raise(SIGPIPE);
    }
}

/**
 * @brief Waits for usbd to answer a register_hub request.
 *
 * A request without an answer is given up, so the IPC client drops an answer
 * that comes later.
 *
 * @param deviceId The device ID of the hub the request is for.
 * @param context The sent request.
 * @return OS_EOK when the answer can be read, OS_ETIMEOUT when none came within
 *         USB_HUB_REGISTER_TIMEOUT_MS, or OS_EUNKNOWN when the wait failed.
 */
static oserr_t
__AwaitHubRegistration(
    _In_ uuid_t                         deviceId,
    _In_ struct gracht_message_context* context)
{
    oserr_t oserr = OS_EUNKNOWN;
    int     status;

    // The wait also returns 0 for a request that failed, so the state of the
    // request is checked as well.
    status = gracht_client_await_timeout(
        GetGrachtClient(), context,
        GRACHT_AWAIT_ASYNC,
        USB_HUB_REGISTER_TIMEOUT_MS
    );
    if (status != 0) {
        if (errno == ETIMEDOUT) {
            oserr = OS_ETIMEOUT;
            ERROR("UsbHubRegister: the USB service did not answer in time (%i ms) to register hub %u",
                  USB_HUB_REGISTER_TIMEOUT_MS, deviceId);
        } else {
            ERROR("UsbHubRegister: hub %u wait failed: errno %i", deviceId, errno);
        }
    } else if (gracht_client_get_status(GetGrachtClient(), context) == GRACHT_MESSAGE_COMPLETED) {
        return OS_EOK;
    } else {
        ERROR("UsbHubRegister: hub %u request was not answered: errno %i", deviceId, errno);
    }

    status = gracht_client_abandon(GetGrachtClient(), context);
    if (status != 0) {
        ERROR("UsbHubRegister: hub %u request could not be given up: errno %i", deviceId, errno);
    }
    return oserr;
}

oserr_t
UsbHubRegister(
    _In_ UsbDevice_t* usbDevice,
    _In_ int          portCount,
    _In_ uint16_t     characteristics)
{
    struct vali_link_message msg          = VALI_MSG_INIT_HANDLE(OSServiceGetUsb());
    uuid_t                   serverHandle = GetNativeHandle(__crt_get_server_iod());
    int                      status;
    oserr_t                  oserr;
    oserr_t                  hubStatus;

    status = sys_usb_register_hub(
        GetGrachtClient(), &msg.base,
        usbDevice->DeviceContext.HubDeviceId,
        usbDevice->Base.Id,
        serverHandle,
        portCount,
        characteristics
    );
    if (status != 0) {
        ERROR("UsbHubRegister: hub %u send failed: %i", usbDevice->Base.Id, status);
        return OS_EUNKNOWN;
    }

    oserr = __AwaitHubRegistration(usbDevice->Base.Id, &msg.base);
    if (oserr != OS_EOK) {
        goto unregister;
    }

    status = sys_usb_register_hub_result(
        GetGrachtClient(), &msg.base,
        &hubStatus
    );
    if (status != 0) {
        ERROR("UsbHubRegister: hub %u decode failed: %i", usbDevice->Base.Id, status);
        oserr = OS_EUNKNOWN;
        goto unregister;
    }

    // usbd keeps no record of a hub it refused, so there is nothing to undo.
    if (hubStatus != OS_EOK) {
        WARNING("UsbHubRegister: hub %u registration rejected: %u", usbDevice->Base.Id, hubStatus);
    }
    return hubStatus;

unregister:
    // usbd has the request, and may have registered the hub or may still do it.
    // It runs commands in the order they were sent, so this one runs after the
    // registration and removes the record. usbd ignores a hub it does not know.
    if (UsbHubUnregister(usbDevice->Base.Id) != OS_EOK) {
        ERROR("UsbHubRegister: hub %u may stay registered without a driver", usbDevice->Base.Id);
    }
    return oserr;
}

oserr_t
UsbHubUnregister(
    _In_ uuid_t deviceId)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(OSServiceGetUsb());
    int                      status;

    status = sys_usb_unregister_hub(GetGrachtClient(), &msg.base, deviceId);
    if (status != 0) {
        ERROR("UsbHubUnregister: hub %u send failed: %i", deviceId, status);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

oserr_t
UsbEventPort(
    _In_ uuid_t  DeviceId,
    _In_ uint8_t PortAddress)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(OSServiceGetUsb());
    int                      status;

    status = sys_usb_port_event(
        GetGrachtClient(),
        &msg.base,
        DeviceId,
        PortAddress
    );
    if (status != 0) {
        ERROR("UsbEventPort: device %u port %u send failed: %i", DeviceId, PortAddress, status);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

oserr_t
UsbPortError(
    _In_ uuid_t  deviceId,
    _In_ uint8_t portAddress)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(OSServiceGetUsb());
    int                      status;

    status = sys_usb_port_error(GetGrachtClient(), &msg.base, deviceId, portAddress);
    if (status != 0) {
        ERROR("UsbPortError: device %u port %u send failed: %i", deviceId, portAddress, status);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

oserr_t
UsbQueryControllerCount(
    _Out_ int* ControllerCount)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(OSServiceGetUsb());
    int                      count;
    int                      status;

    if (ControllerCount == NULL) {
        return OS_EINVALPARAMS;
    }

    status = sys_usb_get_controller_count(GetGrachtClient(), &msg.base);
    if (status != 0) {
        ERROR("UsbQueryControllerCount: send failed: %i", status);
        return OS_EUNKNOWN;
    }

    status = gracht_client_await(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC);
    if (status != 0) {
        ERROR("UsbQueryControllerCount: wait failed: %i", status);
        return OS_EUNKNOWN;
    }

    status = sys_usb_get_controller_count_result(GetGrachtClient(), &msg.base, &count);
    if (status != 0) {
        ERROR("UsbQueryControllerCount: decode failed: %i", status);
        return OS_EUNKNOWN;
    }

    // The caller's count is only written once the whole request has succeeded.
    *ControllerCount = count;
    return OS_EOK;
}

oserr_t
UsbQueryController(
    _In_ int                    Index,
    _In_ USBControllerDevice_t* Controller)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(OSServiceGetUsb());
    uint32_t                 controllerLength = sizeof(struct USBControllerDevice);
    int                      status;

    if (Controller == NULL) {
        return OS_EINVALPARAMS;
    }

    status = sys_usb_get_controller(GetGrachtClient(), &msg.base, Index);
    if (status != 0) {
        ERROR("UsbQueryController: controller %i send failed: %i", Index, status);
        return OS_EUNKNOWN;
    }

    status = gracht_client_await(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC);
    if (status != 0) {
        ERROR("UsbQueryController: controller %i wait failed: %i", Index, status);
        return OS_EUNKNOWN;
    }

    status = sys_usb_get_controller_result(
        GetGrachtClient(),
        &msg.base,
        (uint8_t*)Controller,
        &controllerLength
    );
    if (status != 0) {
        ERROR("UsbQueryController: controller %i decode failed: %i", Index, status);
        return OS_EUNKNOWN;
    }

    // Ensure that the returned controller structure has the expected size
    if (controllerLength != sizeof(struct USBControllerDevice)) {
        ERROR("UsbQueryController: controller %i returned %u bytes, expected %zu",
              Index, controllerLength, sizeof(struct USBControllerDevice));
        return OS_EPROTOCOL;
    }
    return OS_EOK;
}
