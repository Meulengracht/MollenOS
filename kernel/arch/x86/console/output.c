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
 *
 *
 * Boot Output
 * - Records the boot video mode for the syslog service, which draws the
 *   kernel log on the screen. The kernel itself never draws.
 * - Writes kernel log output to the first serial port (COM1).
 */

#include <machine.h>
#include <console.h>
#include <arch/console.h>
#include <arch/io.h>
#include <x86/vbe.h>

static BootTerminal_t g_bootTerminal = { 0 };

static void
__SetTerminalMode(
        _In_ struct VBootVideo* video)
{
    g_bootTerminal.Info.Type                  = OSBOOTVIDEO_TTY;
    g_bootTerminal.Info.Width                 = video->Width;
    g_bootTerminal.Info.Height                = video->Height;
    g_bootTerminal.Info.DepthBits             = 16;
    g_bootTerminal.Info.BytesPerScanline      = 2 * video->Width;
    g_bootTerminal.FrameBufferAddressPhysical = STD_VIDEO_MEMORY;
}

void
OutputInitialize(void)
{
    // Prefer the framebuffer when the loader set one up.
    if (VideoSetBootFramebuffer(&GetMachine()->BootInformation.Video, &g_bootTerminal) == OS_EOK) {
        return;
    }

    // Either headless or terminal mode
    if (!GetMachine()->BootInformation.Video.Pitch) {
        return;
    }
    __SetTerminalMode(&GetMachine()->BootInformation.Video);
}

BootTerminal_t*
ArchConsoleGetTerminal(void)
{
    return &g_bootTerminal;
}

void
ArchConsoleSerialPutChar(
        _In_ int character)
{
    size_t lineStatus      = 0x0;
    size_t characterBuffer = (size_t)(character & 0xFF);

    if (!(g_bootTerminal.AvailableOutputs & VIDEO_UART)) {
        return;
    }

    while (!(lineStatus & 0x20)) {
        ArchIoRead(DeviceIoPortBased, 0x3F8 + 5, 1, &lineStatus);
    }
    ArchIoWrite(DeviceIoPortBased, 0x3F8, 1, characterBuffer);
}

oserr_t
ArchConsoleSerialInitialize(void)
{
    // Initalize the UART port (1)
#ifdef __OSCONFIG_DEBUGMODE
    g_bootTerminal.AvailableOutputs |= VIDEO_UART;
#endif
    return OS_EOK;
}
