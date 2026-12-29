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
 * Which modes of a monitor each chip can show, and the step from a timing of
 * the EDID library to the timing the register code takes.
 */

#ifndef __BCM_DISPLAY_LIMITS_H__
#define __BCM_DISPLAY_LIMITS_H__

#include <bcm_display/hardware.h>
#include <ddk/edid/edid.h>

/**
 * Why a mode is not offered. A mode can have more than one reason, and the
 * first one in this order is returned.
 * None: The mode can be offered.
 * Interlaced: Only progressive modes are supported.
 * PixelRepeat: The mode sends each pixel twice, which the register code does
 *              not set up.
 * ClockLow: The pixel clock is below 25 MHz, the lowest HDMI allows.
 * ClockHigh: The pixel clock is above 297 MHz, the most this driver allows on
 *            any chip.
 * Lanes: The chip's PHY code has no settings of its output lanes for the clock.
 * MonitorClock: The clock is above the highest one the monitor gives.
 * OddWidth: A horizontal value is odd, and the pixel valve of the BCM2711
 *           counts two pixels at a time.
 * Fields: A porch or sync value is 0 or too large for its register field. Only
 *         a damaged or strange EDID has such values.
 * Width: A line is longer than the scaler can hold.
 * ImageSize: The picture does not fit in one image.
 */
enum BcmDisplayLimit {
    BcmDisplayLimitNone = 0,
    BcmDisplayLimitInterlaced,
    BcmDisplayLimitPixelRepeat,
    BcmDisplayLimitClockLow,
    BcmDisplayLimitClockHigh,
    BcmDisplayLimitLanes,
    BcmDisplayLimitMonitorClock,
    BcmDisplayLimitOddWidth,
    BcmDisplayLimitFields,
    BcmDisplayLimitWidth,
    BcmDisplayLimitImageSize
};

/**
 * @brief Tells if a chip can show a timing. Reads no register.
 *
 * @param soc The chip.
 * @param timing The timing, as the EDID library made it.
 * @param monitorMaxClockKhz The highest clock of the monitor
 *                           (EdidMonitor_t.MaxTmdsClockKhz), or 0 when the
 *                           monitor gives none.
 * @return BcmDisplayLimitNone when the mode can be offered, or the reason why
 *         not.
 */
__EXTERN enum BcmDisplayLimit
BcmDisplayCheckTiming(
    _In_ enum BcmDisplaySoC  soc,
    _In_ const EdidTiming_t* timing,
    _In_ uint32_t            monitorMaxClockKhz);

/** @brief Returns the reason as a short text for the log. */
__EXTERN const char*
BcmDisplayLimitText(
    _In_ enum BcmDisplayLimit limit);

/**
 * @brief Converts a timing of the EDID library to the timing the register code
 * takes. That one has no place for interlaced modes and for repeated pixels.
 * Vic is 0 for a mode with an HDMI video code, as its number belongs in the
 * HDMI vendor packet. Every shape but 4:3 and 16:9 becomes
 * BcmDisplayShapeNone, as in Linux.
 *
 * @param timing Timing to convert.
 * @param timingOut Receives the result on success.
 * @return OS_EOK, or OS_ENOTSUPPORTED for an interlaced timing or one with
 *         repeated pixels.
 */
__EXTERN oserr_t
BcmDisplayTimingFromEdid(
    _In_  const EdidTiming_t*      timing,
    _Out_ struct BcmDisplayTiming* timingOut);

#endif //!__BCM_DISPLAY_LIMITS_H__
