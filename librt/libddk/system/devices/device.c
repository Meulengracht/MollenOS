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
 */

#include <ddk/convert/device.h>
#include <ddk/service/service.h>
#include <os/syslog.h>
#include <errno.h>
#include <gracht/link/vali.h>
#include <internal/_utils.h>

#include <sys_device_service_client.h>

// Longest wait for the answer to an unregister request. The device manager
// gives the driver of the device 10 seconds of it.
#define __UNREGISTER_TIMEOUT_MS 20000

oserr_t
DeviceRegister(
    _InOut_   Device_t*    device,
    _In_      unsigned int flags,
    _Out_Opt_ uuid_t*      deviceIdOut)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(OSServiceGetDevice());
    struct sys_device        sysDevice;
    oserr_t                  oserr;
    uuid_t                   id;
    int                      status;

    if (device == NULL) {
        return OS_EINVALPARAMS;
    }

    oserr = to_sys_device(device, &sysDevice);
    if (oserr != OS_EOK) {
        ERROR("DeviceRegister: device description could not be converted: %u", oserr);
        return oserr;
    }

    // The description is copied into the message while it is sent, so it can
    // be freed right after the send, whether the send worked or not.
    status = sys_device_register(GetGrachtClient(), &msg.base, &sysDevice, flags);
    sys_device_destroy(&sysDevice);
    if (status != 0) {
        ERROR("DeviceRegister: send failed: %i", status);
        return OS_EPROTOCOL;
    }

    status = gracht_client_await(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC);
    if (status != 0) {
        ERROR("DeviceRegister: wait failed: %i", status);
        return OS_EPROTOCOL;
    }

    status = sys_device_register_result(GetGrachtClient(), &msg.base, &oserr, &id);
    if (status != 0) {
        ERROR("DeviceRegister: decode failed: %i", status);
        return OS_EPROTOCOL;
    }

    if (oserr != OS_EOK) {
        WARNING("DeviceRegister: registration rejected: %u", oserr);
        return oserr;
    }

    // The id is only stored once the device service has confirmed the device.
    device->Id = id;
    if (deviceIdOut != NULL) {
        *deviceIdOut = id;
    }
    return OS_EOK;
}

oserr_t
DeviceUnregister(
    _In_ uuid_t       deviceId,
    _In_ unsigned int flags)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(OSServiceGetDevice());
    oserr_t                  oserr = OS_EPROTOCOL;
    int                      status;

    status = sys_device_unregister(GetGrachtClient(), &msg.base, deviceId, flags);
    if (status != 0) {
        WARNING("DeviceUnregister: device %u send failed: %i", deviceId, status);
        return OS_EPROTOCOL;
    }

    status = gracht_client_await_timeout(
        GetGrachtClient(),
        &msg.base,
        GRACHT_AWAIT_ASYNC,
        __UNREGISTER_TIMEOUT_MS
    );
    if (status != 0) {
        oserr = errno == ETIMEDOUT ? OS_ETIMEOUT : OS_EPROTOCOL;
        WARNING("DeviceUnregister: device %u wait failed: %u", deviceId, oserr);

        // The request stays with the client until it is given up. A late answer
        // is dropped after this.
        status = gracht_client_abandon(GetGrachtClient(), &msg.base);
        if (status != 0) {
            WARNING("DeviceUnregister: device %u request could not be given up: %i", deviceId, status);
        }
        return oserr;
    }

    status = sys_device_unregister_result(GetGrachtClient(), &msg.base, &oserr);
    if (status != 0) {
        WARNING("DeviceUnregister: device %u decode failed: %i", deviceId, status);
        return OS_EPROTOCOL;
    }

    // Some drivers cannot let go of a device yet and say so for every one.
    if (oserr == OS_ENOTSUPPORTED) {
        TRACE("DeviceUnregister: device %u was not let go by its driver", deviceId);
    } else if (oserr != OS_EOK) {
        WARNING("DeviceUnregister: device %u removal failed: %u", deviceId, oserr);
    }
    return oserr;
}

static oserr_t
__DeviceBusConfigAccess(
    _In_    uuid_t       deviceId,
    _In_    int          direction,
    _In_    unsigned int offset,
    _InOut_ size_t*      value,
    _In_    size_t       width)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(OSServiceGetDevice());
    oserr_t                  oserr = OS_EPROTOCOL;
    size_t                   decoded;
    int                      status;

    if (value == NULL) {
        return OS_EINVALPARAMS;
    }

    decoded = *value;

    status = sys_device_ioctlex(GetGrachtClient(), &msg.base, deviceId, direction, offset, decoded, width);
    if (status != 0) {
        WARNING("__DeviceBusConfigAccess: device %u send failed: %i", deviceId, status);
        return OS_EPROTOCOL;
    }

    status = gracht_client_await(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC);
    if (status != 0) {
        WARNING("__DeviceBusConfigAccess: device %u wait failed: %i", deviceId, status);
        return OS_EPROTOCOL;
    }

    status = sys_device_ioctlex_result(GetGrachtClient(), &msg.base, &oserr, &decoded);
    if (status != 0) {
        WARNING("__DeviceBusConfigAccess: device %u decode failed: %i", deviceId, status);
        return OS_EPROTOCOL;
    }

    if (oserr != OS_EOK) {
        WARNING("__DeviceBusConfigAccess: device %u access rejected: %u", deviceId, oserr);
        return oserr;
    }

    // The caller's value is only written once the whole request has succeeded.
    // Every failure above returns before this point and leaves it unchanged.
    *value = decoded;
    return OS_EOK;
}

oserr_t
DeviceBusReadConfig(
    _In_  uuid_t       deviceId,
    _In_  unsigned int offset,
    _In_  size_t       width,
    _Out_ size_t*      valueOut)
{
    size_t value = 0;

    if (valueOut == NULL) {
        return OS_EINVALPARAMS;
    }

    oserr_t oserr = __DeviceBusConfigAccess(
        deviceId,
        DEVICEMANAGER_IOCTL_EXT_READ,
        offset,
        &value,
        width
    );
    if (oserr == OS_EOK) {
        *valueOut = value;
    }
    return oserr;
}

oserr_t
DeviceBusWriteConfig(
    _In_ uuid_t       deviceId,
    _In_ unsigned int offset,
    _In_ size_t       width,
    _In_ size_t       value)
{
    return __DeviceBusConfigAccess(
        deviceId,
        DEVICEMANAGER_IOCTL_EXT_WRITE,
        offset,
        &value,
        width
    );
}
