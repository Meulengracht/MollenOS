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
 * Framebuffer
 * - The check of the firmware's mode, and the copy of pixels to the framebuffer.
 * - The framebuffer is mapped uncached, so nothing is ever read from it.
 */

#include <os/syslog.h>
#include <string.h>

#include "device.h"

#define __BITS_PER_PIXEL 32

// The largest value of a color, and the number of its bits. A loader stores one of the
// two as the mask of the color.
#define __COLOR_MASK 0xFFU
#define __COLOR_BITS 8U

// The lowest bit of each color in a pixel of an image.
#define __HIGH_POSITION  16U
#define __GREEN_POSITION 8U
#define __LOW_POSITION   0U

static bool
__IsColorAt(
    _In_ const VideoColorComponent_t* color,
    _In_ uint32_t                     position)
{
    return color->Position == position && (color->Mask == __COLOR_MASK || color->Mask == __COLOR_BITS);
}

static bool
__FindPixels(
    _In_  const OSBootVideoDescriptor_t* video,
    _Out_ enum FbDisplayPixels*          pixelsOut)
{
    if (!__IsColorAt(&video->Green, __GREEN_POSITION)) {
        return false;
    }
    if (__IsColorAt(&video->Red, __HIGH_POSITION) && __IsColorAt(&video->Blue, __LOW_POSITION)) {
        *pixelsOut = FbDisplayPixelsXrgb;
        return true;
    }
    if (__IsColorAt(&video->Red, __LOW_POSITION) && __IsColorAt(&video->Blue, __HIGH_POSITION)) {
        *pixelsOut = FbDisplayPixelsXbgr;
        return true;
    }
    return false;
}

oserr_t
FbDisplayFramebufferCheck(
    _In_  const OSBootVideoDescriptor_t* video,
    _Out_ struct FbDisplayFramebuffer*   framebufferOut)
{
    enum FbDisplayPixels pixels;

    if (video->Type != OSBOOTVIDEO_FRAMEBUFFER) {
        ERROR("fb-display: the firmware left no framebuffer (type %u)", (unsigned int)video->Type);
        return OS_ENOTSUPPORTED;
    }
    if (video->DepthBits != __BITS_PER_PIXEL) {
        ERROR("fb-display: a framebuffer with %i bits for each pixel is not supported", video->DepthBits);
        return OS_ENOTSUPPORTED;
    }
    if (!__FindPixels(video, &pixels)) {
        ERROR("fb-display: colors at bits %u, %u, %u with masks 0x%x, 0x%x, 0x%x (red, green, blue) are not supported",
              video->Red.Position, video->Green.Position, video->Blue.Position,
              video->Red.Mask, video->Green.Mask, video->Blue.Mask);
        return OS_ENOTSUPPORTED;
    }

    // The divisions keep every product below its limit, and 32 bits hold both limits.
    // The kernel maps the bytes of all rows, and the copy steps from row to row by them.
    if (video->Width == 0 || video->Height == 0 ||
        video->Width > FB_DISPLAY_MAX_IMAGE_BYTES / DISPLAY_BYTES_PER_PIXEL ||
        video->Height > FB_DISPLAY_MAX_IMAGE_BYTES / (video->Width * DISPLAY_BYTES_PER_PIXEL) ||
        video->BytesPerScanline < video->Width * DISPLAY_BYTES_PER_PIXEL ||
        video->BytesPerScanline > FB_DISPLAY_MAX_FRAMEBUFFER_BYTES / video->Height) {
        ERROR("fb-display: a framebuffer of %zux%zu with %zu bytes for each row is not supported",
              video->Width, video->Height, video->BytesPerScanline);
        return OS_ENOTSUPPORTED;
    }

    *framebufferOut = (struct FbDisplayFramebuffer) {
        .Address = NULL,
        .Width = (uint32_t)video->Width,
        .Height = (uint32_t)video->Height,
        .Stride = video->BytesPerScanline,
        .Pixels = pixels
    };
    return OS_EOK;
}

// Copies pixels with red and blue exchanged. The byte that no color uses is kept. The
// rows of an image can begin at any byte, so each pixel is read and written with memcpy,
// which the compiler turns into one load and one store.
static void
__CopyExchanged(
    _In_ uint8_t*       target,
    _In_ const uint8_t* source,
    _In_ uint32_t       count)
{
    uint32_t pixel;
    uint32_t i;

    for (i = 0; i < count; i++) {
        memcpy(&pixel, source + (size_t)i * sizeof(pixel), sizeof(pixel));
        pixel = (pixel & 0xFF00FF00U) | ((pixel >> 16) & 0xFFU) | ((pixel & 0xFFU) << 16);
        memcpy(target + (size_t)i * sizeof(pixel), &pixel, sizeof(pixel));
    }
}

void
FbDisplayFramebufferWrite(
    _In_ const struct FbDisplayFramebuffer* framebuffer,
    _In_ const struct FbDisplayPicture*     picture,
    _In_ uint32_t                           firstRow,
    _In_ uint32_t                           rowCount)
{
    size_t         rowBytes = (size_t)framebuffer->Width * DISPLAY_BYTES_PER_PIXEL;
    const uint8_t* source;
    uint8_t*       target;
    uint32_t       row;

    for (row = firstRow; row < firstRow + rowCount; row++) {
        target = framebuffer->Address + row * framebuffer->Stride;
        if (picture->Pixels == NULL) {
            memset(target, 0, rowBytes);
            continue;
        }

        source = picture->Pixels + (size_t)row * picture->Stride;
        if (framebuffer->Pixels == FbDisplayPixelsXrgb) {
            memcpy(target, source, rowBytes);
        } else {
            __CopyExchanged(target, source, framebuffer->Width);
        }
    }
}
