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
 * Builders of the HDMI packets of a mode: the CTA-861 AVI InfoFrame for
 * full-range RGB output and the HDMI vendor InfoFrame.
 */

#include <bcm_display/mode.h>
#include <string.h>

// The header of an InfoFrame: type, version, number of payload bytes and
// checksum.
#define __HEADER_BYTES 4U

// AVI InfoFrame header values (CTA-861): version 2, 13 payload bytes.
#define __AVI_VERSION         0x02U
#define __AVI_PAYLOAD_BYTES   13U

// Payload byte 1: Y=0 (RGB), A0=1 (active format information present), S=2
// (underscan). Underscan tells a television that the picture is made for the
// whole screen, so it should not cut the edges off. Linux sends the same.
#define __AVI_BYTE1_ACTIVE_FORMAT 0x10U
#define __AVI_BYTE1_UNDERSCAN     0x02U
// Payload byte 2: M (picture aspect ratio) is 0 for none, 1 for 4:3 and 2 for
// 16:9. R=8 (the active part has the shape of the picture).
#define __AVI_BYTE2_4_3           (1U << 4)
#define __AVI_BYTE2_16_9          (2U << 4)
#define __AVI_BYTE2_SAME          8U
// Payload byte 3: Q=2 (full-range RGB quantization).
#define __AVI_BYTE3_FULL_RANGE    (2U << 2)

// Vendor InfoFrame values (HDMI 1.4): version 1, and the IEEE number of HDMI,
// 0x000C03, with its lowest byte first.
#define __VENDOR_VERSION          0x01U
#define __VENDOR_IEEE_BYTE0       0x03U
#define __VENDOR_IEEE_BYTE1       0x0CU
#define __VENDOR_IEEE_BYTE2       0x00U
// The payload is the IEEE number and the video format byte. With format 1 the
// HDMI video code follows as a fifth byte.
#define __VENDOR_PAYLOAD_BYTES    4U
#define __VENDOR_FORMAT_CODE      (1U << 5)

// Writes the checksum of an InfoFrame. All bytes of a frame add up to a
// multiple of 256.
static void
__WriteChecksum(
    _InOut_ uint8_t* frame)
{
    uint32_t length = __HEADER_BYTES + frame[2];
    uint32_t sum = 0;

    frame[3] = 0;
    for (uint32_t i = 0; i < length; i++) {
        sum += frame[i];
    }
    frame[3] = (uint8_t)((0U - sum) & 0xFFU);
}

static uint8_t
__AspectField(
    _In_ enum BcmDisplayShape shape)
{
    switch (shape) {
        case BcmDisplayShape4To3:
            return __AVI_BYTE2_4_3;
        case BcmDisplayShape16To9:
            return __AVI_BYTE2_16_9;
        case BcmDisplayShapeNone:
            break;
    }
    return 0;
}

void
BcmDisplayBuildAviInfoFrame(
    _In_  const struct BcmDisplayTiming* timing,
    _Out_ uint8_t                        frameOut[BCM_DISPLAY_AVI_FRAME_BYTES])
{
    memset(frameOut, 0, BCM_DISPLAY_AVI_FRAME_BYTES);
    frameOut[0] = BCM_DISPLAY_AVI_INFOFRAME_TYPE;
    frameOut[1] = __AVI_VERSION;
    frameOut[2] = __AVI_PAYLOAD_BYTES;
    frameOut[4] = __AVI_BYTE1_ACTIVE_FORMAT | __AVI_BYTE1_UNDERSCAN;
    frameOut[5] = __AspectField(timing->Shape) | __AVI_BYTE2_SAME;
    frameOut[6] = __AVI_BYTE3_FULL_RANGE;

    // A mode with an HDMI video code is announced in the vendor packet only.
    frameOut[7] = timing->HdmiVideoCode != 0 ? 0 : (timing->Vic & 0x7FU);
    __WriteChecksum(frameOut);
}

void
BcmDisplayBuildVendorInfoFrame(
    _In_  const struct BcmDisplayTiming* timing,
    _Out_ uint8_t                        frameOut[BCM_DISPLAY_VENDOR_FRAME_BYTES])
{
    memset(frameOut, 0, BCM_DISPLAY_VENDOR_FRAME_BYTES);
    frameOut[0] = BCM_DISPLAY_VENDOR_INFOFRAME_TYPE;
    frameOut[1] = __VENDOR_VERSION;
    frameOut[2] = __VENDOR_PAYLOAD_BYTES;
    frameOut[4] = __VENDOR_IEEE_BYTE0;
    frameOut[5] = __VENDOR_IEEE_BYTE1;
    frameOut[6] = __VENDOR_IEEE_BYTE2;
    if (timing->HdmiVideoCode != 0) {
        frameOut[2] = __VENDOR_PAYLOAD_BYTES + 1U;
        frameOut[7] = __VENDOR_FORMAT_CODE;
        frameOut[8] = timing->HdmiVideoCode;
    }
    __WriteChecksum(frameOut);
}

uint32_t
BcmDisplayPacketWord(
    _In_ const uint8_t bytes[BCM_DISPLAY_HDMI_PACKET_STRIDE],
    _In_ uint32_t      word)
{
    const uint8_t* group = &bytes[(word / 2U) * 7U];

    if ((word & 1U) == 0) {
        return (uint32_t)group[0] | ((uint32_t)group[1] << 8) | ((uint32_t)group[2] << 16);
    }
    return (uint32_t)group[3] | ((uint32_t)group[4] << 8) |
           ((uint32_t)group[5] << 16) | ((uint32_t)group[6] << 24);
}
