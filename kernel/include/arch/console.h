/**
 * Copyright, Philip Meulengracht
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
 * Console Interface
 * - Boot framebuffer descriptor and kernel serial port provided by each
 *   architecture. The kernel does not draw on the screen.
 */

#ifndef __VALI_ARCH_CONSOLE_H__
#define __VALI_ARCH_CONSOLE_H__

#include <os/osdefs.h>
#include <os/types/video.h>

/**
 * @brief Describes the boot video mode and available kernel log outputs.
 *
 * AvailableOutputs holds VIDEO_* flags. The kernel only prints to the serial
 * port (VIDEO_UART). Info and FrameBufferAddressPhysical describe the boot
 * video mode so the syslog service can map and draw on the framebuffer.
 */
typedef struct BootTerminal {
    unsigned int            AvailableOutputs;
    OSBootVideoDescriptor_t Info;
    uintptr_t               FrameBufferAddressPhysical;
} BootTerminal_t;

// The serial port is initialized and the kernel log can print to it.
#define VIDEO_UART 0x00000001

/**
 * @brief Returns the boot video mode and available outputs.
 *
 * @return Pointer to the architecture's static boot terminal descriptor.
 */
KERNELAPI BootTerminal_t* KERNELABI
ArchConsoleGetTerminal(void);

/**
 * @brief Initializes the serial output port for kernel logging.
 *
 * @return OS_EOK when the serial port is ready, or an error if unavailable.
 */
KERNELAPI oserr_t KERNELABI
ArchConsoleSerialInitialize(void);

/**
 * @brief Writes a character to the default serial port if available.
 *
 * @param character Character to write.
 */
KERNELAPI void KERNELABI
ArchConsoleSerialPutChar(
    _In_ int character);

#endif //!__VALI_ARCH_CONSOLE_H__
