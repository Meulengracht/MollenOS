/**
 * Copyright 2026, Philip Meulengracht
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
 * Wrapper for OSIOCTLREQUEST_DEVICE_CONNECTIONS.
 */

#include <ddk/devices/connections.h>
#include <os/device.h>
#include <string.h>

oserr_t
DeviceConnectionsQuery(
    _In_  uuid_t                           device,
    _In_  uint32_t                         index,
    _Out_ struct DeviceConnectionsRequest* answer)
{
    struct DeviceConnectionsRequest request = { 0 };
    oserr_t                         status;

    if (answer == NULL) {
        return OS_EINVALPARAMS;
    }

    // The answer arrives in temporary storage, so a failed request leaves
    // the caller's copy as it was.
    request.Version = DEVICE_CONNECTIONS_VERSION;
    request.Index = index;
    status = OSDeviceIOCtl(
        device,
        OSIOCTLREQUEST_DEVICE_CONNECTIONS,
        &request,
        sizeof(struct DeviceConnectionsRequest)
    );
    if (status != OS_EOK) {
        return status;
    }

    // The path must end inside its array before a driver reads it.
    if (memchr(request.Connection.Controller, 0, sizeof(request.Connection.Controller)) == NULL) {
        return OS_EPROTOCOL;
    }

    *answer = request;
    return OS_EOK;
}
