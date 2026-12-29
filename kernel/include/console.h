/* MollenOS
 *
 * Copyright 2011 - 2017, Philip Meulengracht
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
 * Boot Video Query
 * - Hands the boot video mode to userspace. The kernel does not draw on the
 *   screen. The syslog service does.
 */

#ifndef __CONSOLE_INTERFACE_H__
#define __CONSOLE_INTERFACE_H__

#include <os/osdefs.h>
#include <os/types/video.h>
#include <arch/console.h>
#include <vboot/vboot.h>

/**
 * @brief Describes the loader's boot framebuffer in a boot terminal, so the
 * syslog service can map it and draw the kernel log there.
 *
 * The loader passes the framebuffer the same way on every architecture, so
 * every architecture uses this to fill its terminal. Color masks and positions
 * are copied as the loader gave them. The syslog service checks whether it
 * can draw in this format.
 *
 * @param video    Boot video mode from VBoot.
 * @param terminal Terminal to fill. Its outputs are left as they are.
 * @return OS_EOK if the terminal now describes a framebuffer, or OS_ENOENT if
 *         the loader gave no framebuffer. The terminal is unchanged then.
 */
KERNELAPI oserr_t KERNELABI
VideoSetBootFramebuffer(
	_In_  const struct VBootVideo* video,
	_Out_ BootTerminal_t*          terminal);

/**
 * @brief Copies the boot video mode. Userspace reads it through the system
 * query call, so the syslog service knows how to draw on the framebuffer.
 *
 * @param videoDescriptor Receives the boot video mode.
 * @return OS_EOK on success, or OS_ENOTSUPPORTED for a NULL argument.
 */
KERNELAPI oserr_t KERNELABI
VideoQuery(
	_Out_ OSBootVideoDescriptor_t *videoDescriptor);

#endif //!__CONSOLE_INTERFACE_H__
