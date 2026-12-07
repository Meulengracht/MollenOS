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

#include <ddk/utils.h>
#include <gracht/link/vali.h>
#include "manager.h"
#include <usb/usb.h>
#include <stdlib.h>

#include <sys_usb_service_server.h>

void ServiceInitialize(
        _In_ struct ServiceStartupOptions* startupOptions)
{
    // Initialize the USB core.
    if (UsbCoreInitialize() != OS_EOK) {
        exit(-1);
    }

    // The USB core must be ready before the server handles requests.
    gracht_server_register_protocol(startupOptions->Server, &sys_usb_server_protocol);
}
