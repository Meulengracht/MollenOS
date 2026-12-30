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
 * Wrapper for OSIOCTLREQUEST_DISPLAY_STOP_FIRMWARE.
 */

#include <ddk/devices/display_firmware.h>
#include <os/device.h>

oserr_t
DeviceDisplayStopFirmware(
    _In_ uuid_t device)
{
    // The wire request requires a zero word even though the request has no
    // arguments. deviced finds the firmware driver itself.
    uint32_t reserved = 0;

    return OSDeviceIOCtl(
        device,
        OSIOCTLREQUEST_DISPLAY_STOP_FIRMWARE,
        &reserved,
        sizeof(uint32_t)
    );
}
