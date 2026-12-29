/**
 * Copyright 2016, Philip Meulengracht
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
 * - Describes the boot framebuffer from VBoot, and hands the boot video mode
 *   to userspace. The kernel does not draw on the screen. The syslog service
 *   does.
 */

#include <arch/console.h>
#include <console.h>
#include <string.h>

oserr_t
VideoQuery(
	_Out_ OSBootVideoDescriptor_t* videoDescriptor)
{
	if (videoDescriptor == NULL || ArchConsoleGetTerminal() == NULL) {
		return OS_ENOTSUPPORTED;
	}

	memcpy(videoDescriptor, &ArchConsoleGetTerminal()->Info, sizeof(OSBootVideoDescriptor_t));
	return OS_EOK;
}

oserr_t
VideoSetBootFramebuffer(
	_In_  const struct VBootVideo* video,
	_Out_ BootTerminal_t*          terminal)
{
	// A zero address means the loader found no framebuffer. It may still have
	// given a text mode, which only an architecture with one handles.
	if (!video->FrameBuffer) {
		return OS_ENOENT;
	}

	terminal->Info.Type                  = OSBOOTVIDEO_FRAMEBUFFER;
	terminal->FrameBufferAddressPhysical = (uintptr_t)video->FrameBuffer;
	terminal->Info.Width                 = video->Width;
	terminal->Info.Height                = video->Height;
	terminal->Info.DepthBits             = (int)video->BitsPerPixel;
	terminal->Info.BytesPerScanline      = video->Pitch;
	terminal->Info.Red.Position          = (int)video->RedPosition;
	terminal->Info.Red.Mask              = (int)video->RedMask;
	terminal->Info.Blue.Position         = (int)video->BluePosition;
	terminal->Info.Blue.Mask             = (int)video->BlueMask;
	terminal->Info.Green.Position        = (int)video->GreenPosition;
	terminal->Info.Green.Mask            = (int)video->GreenMask;
	terminal->Info.Alpha.Position        = (int)video->ReservedPosition;
	terminal->Info.Alpha.Mask            = (int)video->ReservedMask;
	return OS_EOK;
}
