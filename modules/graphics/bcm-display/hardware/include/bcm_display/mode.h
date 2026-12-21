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
 * Display timing, plane description and CEA-861 AVI InfoFrame encoding for
 * the fixed 1920x1080 @ 60 Hz HDMI mode used in Stage 4.
 */

#ifndef __BCM_DISPLAY_MODE_H__
#define __BCM_DISPLAY_MODE_H__

#include <display/types.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Standard HDMI packet RAM stride per InfoFrame slot (bytes).
#define BCM_DISPLAY_HDMI_PACKET_STRIDE 0x24U

// AVI InfoFrame header type code (CEA-861) and HDMI RAM packet slot index.
#define BCM_DISPLAY_AVI_INFOFRAME_TYPE 0x82U
#define BCM_DISPLAY_AVI_PACKET_ID      (BCM_DISPLAY_AVI_INFOFRAME_TYPE - 0x80U)
#define BCM_DISPLAY_AVI_FRAME_BYTES    17U

// Minimum HVS core clock requested before enabling output (Hz).
#define BCM_DISPLAY_HVS_CORE_MIN_HZ    500000000ULL
// Minimum HDMI state machine clock requested (Hz).
#define BCM_DISPLAY_HDMI_HSM_FLOOR_HZ  120000000ULL

/** @brief Progressive display timing parameters for one output mode. */
struct BcmDisplayTiming {
    uint32_t HActive;
    uint32_t HFrontPorch;
    uint32_t HSyncWidth;
    uint32_t HBackPorch;
    uint32_t VActive;
    uint32_t VFrontPorch;
    uint32_t VSyncWidth;
    uint32_t VBackPorch;
    uint64_t PixelClockHz;
    uint32_t RefreshMillihertz;
    uint8_t  Vic;
    bool     HSyncPositive;
    bool     VSyncPositive;
};

/**
 * @brief One unscaled linear RGB plane handed to the scaler display list.
 * DeviceAddress is the bus or IOVA address the scaler reads directly.
 * Stride is the byte distance between rows.
 */
struct BcmDisplayPlane {
    enum DisplayFormat Format;
    uint32_t           Width;
    uint32_t           Height;
    uint32_t           Stride;
    uint64_t           DeviceAddress;
};

/** @brief Returns the fixed 1920x1080 @ 60 Hz timing table (CEA VIC 16). */
__EXTERN const struct BcmDisplayTiming*
BcmDisplayFixedMode1080p60(void);

/**
 * @brief Computes the minimum HDMI state machine (HSM) clock for a TMDS rate.
 * Leaves a 1% margin above the TMDS rate with a 120 MHz floor.
 */
__EXTERN uint64_t
BcmDisplayHdmiHsmMinRate(
    _In_ uint64_t tmdsRateHz);

/**
 * @brief Computes the minimum pixel BVB clock for a TMDS rate.
 * Returns 75 MHz up to 148.5 MHz, 150 MHz up to 297 MHz, else 300 MHz.
 */
__EXTERN uint64_t
BcmDisplayHdmiBvbMinRate(
    _In_ uint64_t tmdsRateHz);

/**
 * @brief Builds a 17-byte CEA-861 AVI InfoFrame (version 2) for full-range
 * RGB output with the given VIC and 16:9 aspect ratio.
 */
__EXTERN void
BcmDisplayBuildAviInfoFrame(
    _In_  uint8_t vic,
    _Out_ uint8_t frameOut[BCM_DISPLAY_AVI_FRAME_BYTES]);

#endif //!__BCM_DISPLAY_MODE_H__
