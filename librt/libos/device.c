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

#include <errno.h>
#include <os/services/lookup.h>
#include <os/device.h>
#include <os/mollenos.h>
#include <gracht/link/vali.h>
#include <internal/_gracht.h>
#include <internal/_utils.h>

#include <ctt_driver_service_client.h>
#include <sys_device_service_client.h>

oserr_t
OSDeviceIOCtl(
    _In_ uuid_t              deviceID,
    _In_ enum OSIOCtlRequest request,
    _In_ void*               buffer,
    _In_ size_t              length)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(OSServiceGetDevice());
    oserr_t                  oserr = OS_EPROTOCOL;
    uint8_t*                 u8 = buffer;
    int                      status;
    uint32_t                 decodedLength;

    // Let us do a relatively generous but simple length check, our
    // IPC does not allow that many bytes either
    if (length >= UINT32_MAX) {
        return OS_EINVALPARAMS;
    }
    decodedLength = (uint32_t)length;

    status = sys_device_ioctl(
        GetGrachtClient(), &msg.base,
        deviceID,
        (unsigned int)request,
        u8,
        length
    );
    if (status) {
        // We don't know whether the PCI operation ran. Return a transport error
        // so the caller keeps its state and retries cleanup. OS_EBUSY or OS_EOK
        // would incorrectly imply a known service result.
        return OS_EPROTOCOL;
    }

    status = gracht_client_await(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC);
    if (status) {
        return OS_EPROTOCOL;
    }

    status = sys_device_ioctl_result(
        GetGrachtClient(), &msg.base,
        u8,
        &decodedLength,
        &oserr
    );
    if (status || (oserr == OS_EOK && (request & __IOCTL_IN) && decodedLength != length)) {
        return OS_EPROTOCOL;
    }
    return oserr;
}

oserr_t
OSDeviceIOCtl2(
    _In_ uuid_t              deviceID,
    _In_ uuid_t              driverID,
    _In_ enum OSIOCtlRequest request,
    _In_ void*               buffer,
    _In_ size_t              length)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(driverID);
    oserr_t                  oserr = OS_EPROTOCOL;
    uint8_t*                 u8 = buffer;
    int                      status;
    uint32_t                 decodedLength;

    // Let us do a relatively generous but simple length check, our
    // IPC does not allow that many bytes either
    if (length >= UINT32_MAX) {
        return OS_EINVALPARAMS;
    }
    decodedLength = (uint32_t)length;
    status = ctt_driver_ioctl(
        GetGrachtClient(), &msg.base,
        deviceID,
        (unsigned int)request,
        u8,
        length
    );
    if (status) {
        return OS_EPROTOCOL;
    }

    oserr = __GrachtAwaitCompleted(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC);
    if (oserr != OS_EOK) {
        return oserr;
    }

    status = ctt_driver_ioctl_result(
        GetGrachtClient(), &msg.base,
        u8,
        &decodedLength,
        &oserr
    );
    if (status) {
        return OS_EPROTOCOL;
    }
    return oserr;
}
