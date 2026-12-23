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
 * The answers to two requests of the driver contract, shared by every driver
 * module. deviced sends them:
 * - stop, during a system shutdown. It runs the module's OnUnload.
 * - remove_device, when a device is gone. It runs the module's OnDeviceRemove.
 *   Every driver module defines that function, so one that lacks it does not
 *   link.
 *
 * This file is kept apart from module.c on purpose. The linker takes a file
 * of the runtime library only when the program needs one of its functions.
 * A driver that serves the driver contract builds the generated server
 * (ctt_driver_service_server.c), which calls the functions below, so this file
 * is linked into it. A module that does not serve the contract, such as a
 * filesystem, never takes this file. It could not link it either, as the
 * answer functions come from the generated server.
 */

#include <ddk/devices/device.h>
#include <os/osdefs.h>
#include <os/syslog.h>

#include <ctt_driver_service_server.h>

// module.c: runs OnUnload once, see there.
extern oserr_t __crt_module_stop(void);

// The module: lets one device go, and returns the answer to the request
// (remove_device in protocols/contracts/driver.gr). It runs in a job of its own
// and may wait.
extern oserr_t OnDeviceRemove(uuid_t deviceId, enum DeviceRemoveReason reason);

void
ctt_driver_stop_invocation(
    _In_ struct gracht_message* message)
{
    oserr_t oserr;
    int     status;

    NOTICE("ctt_driver_stop_invocation stopping the driver for a system shutdown");
    oserr = __crt_module_stop();
    if (oserr != OS_EOK) {
        WARNING("ctt_driver_stop_invocation the driver is already stopping: %u", oserr);
    }

    // The event loop has ended or ends at its next event, but the answer is
    // sent on the server link directly and does not need it.
    status = ctt_driver_stop_response(message, oserr);
    if (status != 0) {
        ERROR("ctt_driver_stop_invocation failed to send the answer: %i", status);
    }
}

void
ctt_driver_remove_device_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const unsigned int     reason)
{
    oserr_t oserr;
    int     status;

    if (reason > DeviceRemoveLeaving) {
        ERROR("ctt_driver_remove_device_invocation device %u is removed for the unknown reason %u",
              deviceId, reason);
        oserr = OS_EINVALPARAMS;
    } else {
        oserr = OnDeviceRemove(deviceId, (enum DeviceRemoveReason)reason);
    }

    // deviced logs an answer that is an error.
    status = ctt_driver_remove_device_response(message, oserr);
    if (status != 0) {
        ERROR("ctt_driver_remove_device_invocation failed to send the answer for device %u: %i",
              deviceId, status);
    }
}
