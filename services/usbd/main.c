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
 * USB Manager
 * - Tracks USB controllers and their devices.
 */

#include <os/syslog.h>
#include <gracht/link/vali.h>
#include "manager.h"
#include <usb/usb.h>
#include <errno.h>
#include <internal/_utils.h>
#include <stdlib.h>

#include <sys_device_service_client.h>
#include <sys_usb_service_server.h>

// The events of deviced, in topology.c.
extern const struct sys_device_client_events g_usbDeviceEvents;

void ServiceInitialize(
        _In_ struct ServiceStartupOptions* startupOptions)
{
    // Initialize the USB core.
    if (UsbCoreInitialize() != OS_EOK) {
        exit(-1);
    }

    // deviced tells usbd when the driver of a USB device has ended. The events are
    // registered before a device is, which takes a controller first.
    if (sys_device_client_register(GetGrachtClient(), &g_usbDeviceEvents) != 0) {
        ERROR("USB: registering the events of the device service failed: %i", errno);
        exit(-1);
    }

    // The USB core must be ready before the server handles requests.
    gracht_server_register_protocol(startupOptions->Server, &sys_usb_server_protocol);
}
