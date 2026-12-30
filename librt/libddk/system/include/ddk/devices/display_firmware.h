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
 * Requests for drivers of display devices that deviced forwards to the
 * platform firmware.
 */

#ifndef __DDK_DEVICES_DISPLAY_FIRMWARE_H__
#define __DDK_DEVICES_DISPLAY_FIRMWARE_H__

#include <ddk/ddkdefs.h>

_CODE_BEGIN

/**
 * @brief Tell the platform firmware to stop driving the display.
 * On a Raspberry Pi the VideoCore firmware drives the display from boot on.
 * A display driver calls this once it has the display scaler, and before it
 * programs the scaler, the pixel valves and HDMI itself. deviced forwards the
 * request to the driver that talks to the firmware (the driver that enabled
 * DEVICE_CONTROLLER_FIRMWARE, see ddk/devices/controller.h), which sends the
 * firmware property tag NOTIFY_DISPLAY_DONE (0x00030066).
 *
 * What the firmware does on this request is not documented by Raspberry Pi.
 * The call returns once the firmware has answered. It is safe to repeat. A
 * failure leaves the display as the firmware drives it, and Linux only warns
 * in that case.
 *
 * Only the driver of a prepared scaler may ask: a device whose firmware node
 * is "brcm,bcm2711-hvs" (Raspberry Pi 4) or "brcm,bcm2712-hvs" (Raspberry Pi
 * 5 and Compute Module 5).
 *
 * @param device Prepared scaler device assigned to this driver.
 * @return OS_EOK when the firmware has accepted the request.
 *         OS_EPERMISSIONS when the caller is not the device's driver.
 *         OS_EBUSY before DevicePrepare, or when the firmware driver has no
 *         free message slot because earlier requests still wait for answers.
 *         OS_ENOTSUPPORTED when the device is not a scaler, and on buses that
 *         do not take this request.
 *         OS_ENOTCONNECTED when no driver serves firmware requests: none has
 *         enabled DEVICE_CONTROLLER_FIRMWARE, or the one that did has ended.
 *         Nothing reached the firmware.
 *         OS_ECONNABORTED when the firmware driver was found gone while the
 *         request was sent. Later requests then give OS_ENOTCONNECTED.
 *         OS_ETIMEOUT when the firmware driver did not answer in time (3500
 *         ms in deviced), or the firmware did not answer the driver in time
 *         (3 seconds in the Raspberry Pi firmware driver). The call can
 *         therefore block for up to about 3.5 seconds.
 *         OS_EDEVFAULT when the firmware could not parse the request, or the
 *         firmware driver failed it with OS_ENOTSUPPORTED.
 *         OS_EPROTOCOL when the firmware answered the message but not the
 *         request, which is how older firmware refuses a tag it does not
 *         know, or when the request or its answer could not be transported.
 *         OS_ENOENT when the firmware driver's device does not serve requests
 *         at this time, for example while it is torn down.
 */
DDKDECL(oserr_t,
DeviceDisplayStopFirmware(
    _In_ uuid_t device));

_CODE_END

#endif //!__DDK_DEVICES_DISPLAY_FIRMWARE_H__
