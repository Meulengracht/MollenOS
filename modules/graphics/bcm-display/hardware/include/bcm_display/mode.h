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
 * Description of an output mode and of an image plane, the clock rates and
 * times that follow from a mode, and the HDMI packets that announce it.
 */

#ifndef __BCM_DISPLAY_MODE_H__
#define __BCM_DISPLAY_MODE_H__

#include <ddk/display/types.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Standard HDMI packet RAM stride per InfoFrame slot (bytes).
#define BCM_DISPLAY_HDMI_PACKET_STRIDE 0x24U

// AVI InfoFrame header type code (CEA-861) and HDMI RAM packet slot index.
#define BCM_DISPLAY_AVI_INFOFRAME_TYPE 0x82U
#define BCM_DISPLAY_AVI_PACKET_ID      (BCM_DISPLAY_AVI_INFOFRAME_TYPE - 0x80U)
#define BCM_DISPLAY_AVI_FRAME_BYTES    17U

// HDMI vendor InfoFrame header type code and HDMI RAM packet slot index. The
// frame is 9 bytes with an HDMI video code and 8 bytes without one.
#define BCM_DISPLAY_VENDOR_INFOFRAME_TYPE 0x81U
#define BCM_DISPLAY_VENDOR_PACKET_ID      (BCM_DISPLAY_VENDOR_INFOFRAME_TYPE - 0x80U)
#define BCM_DISPLAY_VENDOR_FRAME_BYTES    9U

// Minimum HVS core clock requested before enabling output (Hz).
#define BCM_DISPLAY_HVS_CORE_MIN_HZ    500000000ULL
// Minimum HDMI state machine clock requested (Hz).
#define BCM_DISPLAY_HDMI_HSM_FLOOR_HZ  120000000ULL

/**
 * @brief Width to height of the picture as the viewer sees it, as far as the
 * AVI packet can name it.
 * None: Any other shape, for example 16:10 or 64:27. The packet leaves the
 *       field empty.
 */
enum BcmDisplayShape {
    BcmDisplayShapeNone = 0,
    BcmDisplayShape4To3,
    BcmDisplayShape16To9
};

/**
 * @brief How the output drives the monitor.
 * Dvi: Pixels only. The monitor gets no packet.
 * Hdmi: The monitor gets the packets of HDMI.
 */
enum BcmDisplaySignal {
    BcmDisplaySignalDvi = 0,
    BcmDisplaySignalHdmi
};

/**
 * @brief Progressive display timing parameters for one output mode.
 * Vic: The CTA-861 video code of the mode, or 0 when it has none.
 * HdmiVideoCode: The HDMI 1.4 number of the mode, 1 to 4, or 0 when it has
 *                none. The number goes in the HDMI vendor packet, and the AVI
 *                packet then has no video code.
 * Shape: The shape of the picture for the AVI packet.
 */
struct BcmDisplayTiming {
    uint32_t             HActive;
    uint32_t             HFrontPorch;
    uint32_t             HSyncWidth;
    uint32_t             HBackPorch;
    uint32_t             VActive;
    uint32_t             VFrontPorch;
    uint32_t             VSyncWidth;
    uint32_t             VBackPorch;
    uint64_t             PixelClockHz;
    uint32_t             RefreshMillihertz;
    uint8_t              Vic;
    uint8_t              HdmiVideoCode;
    enum BcmDisplayShape Shape;
    bool                 HSyncPositive;
    bool                 VSyncPositive;
};

/**
 * @brief Everything EnableOutput needs to know about a mode.
 * Timing: The timing of the mode.
 * Signal: How the monitor is driven.
 * VendorPacket: The monitor takes the HDMI vendor packet, which its EDID says.
 *               It then gets the packet in every mode, as in Linux. A timing
 *               with an HDMI video code needs it. Not used for a DVI monitor.
 */
struct BcmDisplayOutputMode {
    struct BcmDisplayTiming Timing;
    enum BcmDisplaySignal   Signal;
    bool                    VendorPacket;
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
 * @brief Returns how long a number of frames takes, in microseconds, rounded
 * down.
 *
 * @param refreshMillihertz The refresh rate of the mode. 0 stands for an
 *                          output without a mode and counts as 60 Hz.
 * @param frames The number of frames.
 */
__EXTERN uint64_t
BcmDisplayFramesToUs(
    _In_ uint32_t refreshMillihertz,
    _In_ uint32_t frames);

/**
 * @brief Returns how long the pixel valve may take to stop its video, in
 * microseconds: three frames, and at least 50 ms. The pixel valve ends the
 * frame it sends before it stops.
 *
 * @param refreshMillihertz The refresh rate as BcmDisplayFramesToUs takes it.
 */
__EXTERN uint32_t
BcmDisplayVideoStopTimeoutUs(
    _In_ uint32_t refreshMillihertz);

/**
 * @brief Builds the 17-byte CTA-861 AVI InfoFrame (version 2) of a mode for
 * full-range RGB output.
 */
__EXTERN void
BcmDisplayBuildAviInfoFrame(
    _In_  const struct BcmDisplayTiming* timing,
    _Out_ uint8_t                        frameOut[BCM_DISPLAY_AVI_FRAME_BYTES]);

/**
 * @brief Builds the HDMI vendor InfoFrame of a mode. It carries the HDMI video
 * code when the mode has one. Without a code the frame is one byte shorter and
 * the last byte of frameOut is 0.
 */
__EXTERN void
BcmDisplayBuildVendorInfoFrame(
    _In_  const struct BcmDisplayTiming* timing,
    _Out_ uint8_t                        frameOut[BCM_DISPLAY_VENDOR_FRAME_BYTES]);

/**
 * @brief Returns one word of the packet memory for a packet slot. Two words
 * hold 7 bytes of the packet: 3 in the first word and 4 in the second.
 *
 * @param bytes The packet, with zeros up to the size of the slot.
 * @param word Index of the word in the slot.
 */
__EXTERN uint32_t
BcmDisplayPacketWord(
    _In_ const uint8_t bytes[BCM_DISPLAY_HDMI_PACKET_STRIDE],
    _In_ uint32_t      word);

#endif //!__BCM_DISPLAY_MODE_H__
