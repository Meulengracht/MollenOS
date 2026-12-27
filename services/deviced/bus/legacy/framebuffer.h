/**
 * MollenOS
 *
 * Copyright (C) Philip Meulengracht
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
 * The framebuffer that the firmware set up before the system started, as a device.
 * No bus reports it, so the device manager registers it itself. See framebuffer.c.
 */

#ifndef __DEVICED_BUS_LEGACY_FRAMEBUFFER_H__
#define __DEVICED_BUS_LEGACY_FRAMEBUFFER_H__

#include <os/osdefs.h>
#include <startup.h>

/**
 * @brief Register the boot framebuffer when the kernel reports one. This is a step of
 * device startup, and only the first call does the work, as the answer of the kernel
 * never changes.
 *
 * The device starts the display driver for the framebuffer (modules/graphics/fb-display).
 * A framebuffer that cannot be registered is logged, and the system starts without that
 * driver. syslogd then draws the log on the framebuffer itself.
 *
 * @param result Receives DmStartupComplete.
 */
__EXTERN void
BootFramebufferEnumerate(
    _Out_ struct DmStartupResult* result);

#endif // __DEVICED_BUS_LEGACY_FRAMEBUFFER_H__
