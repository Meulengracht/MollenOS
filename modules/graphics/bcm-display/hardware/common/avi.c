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
 * CEA-861 AVI InfoFrame builder for full-range RGB HDMI output.
 */

#include <bcm_display/mode.h>
#include <string.h>

// AVI InfoFrame header values (CEA-861): version 2, 13 payload bytes.
#define __AVI_VERSION         0x02U
#define __AVI_PAYLOAD_BYTES   13U

// Payload byte 1: Y=0 (RGB), A0=1 (active format information present).
#define __AVI_BYTE1_ACTIVE_FORMAT 0x10U
// Payload byte 2: M=2 (16:9 picture aspect ratio), R=8 (same as coded).
#define __AVI_BYTE2_16_9_SAME     ((2U << 4) | 8U)
// Payload byte 3: Q=2 (full-range RGB quantization).
#define __AVI_BYTE3_FULL_RANGE    (2U << 2)

void
BcmDisplayBuildAviInfoFrame(
    _In_  uint8_t vic,
    _Out_ uint8_t frameOut[BCM_DISPLAY_AVI_FRAME_BYTES])
{
    uint32_t sum = 0;

    memset(frameOut, 0, BCM_DISPLAY_AVI_FRAME_BYTES);
    frameOut[0] = BCM_DISPLAY_AVI_INFOFRAME_TYPE;
    frameOut[1] = __AVI_VERSION;
    frameOut[2] = __AVI_PAYLOAD_BYTES;
    frameOut[3] = 0; // Checksum placeholder.
    frameOut[4] = __AVI_BYTE1_ACTIVE_FORMAT;
    frameOut[5] = __AVI_BYTE2_16_9_SAME;
    frameOut[6] = __AVI_BYTE3_FULL_RANGE;
    frameOut[7] = vic & 0x7FU;

    for (uint32_t i = 0; i < BCM_DISPLAY_AVI_FRAME_BYTES; i++) {
        sum += frameOut[i];
    }
    frameOut[3] = (uint8_t)((0U - sum) & 0xFFU);
}
