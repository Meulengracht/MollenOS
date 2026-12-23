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
 * The limits of the BCM2711 and the BCM2712 for the modes of a monitor
 * (docs/display-modes-hotplug-design.md, 4.4).
 */

#include <bcm_display/limits.h>
#include <string.h>

// The pixel clocks of this driver, in kHz. HDMI allows no slower clock. The
// upper end is the owner's choice for this stage. Above 340 MHz HDMI needs
// scrambling, which the driver does not have.
#define __MIN_CLOCK_KHZ 25000U
#define __MAX_CLOCK_KHZ 297000U

// Both image formats of the display contract have 4 bytes for each pixel.
#define __BYTES_PER_PIXEL 4U

// The largest values of the HDMI timing registers (HORZA, HORZB, VERTA and
// VERTB), which are the same on both chips. The code that writes them does not
// mask a value, so a larger one would change the field next to it. The widths
// are those of the VC5_HDMI_* masks of Linux. The width of the vertical back
// porch (9 bits) was not checked there.
#define __MAX_H_FRONT_PORCH 0x1FFFU
#define __MAX_H_SYNC_WIDTH  0x7FFU
#define __MAX_H_BACK_PORCH  0x7FFU
#define __MAX_V_ACTIVE      0x1FFFU
#define __MAX_V_FRONT_PORCH 0x7FU
#define __MAX_V_SYNC_WIDTH  0x1FU
#define __MAX_V_BACK_PORCH  0x1FFU

/**
 * The limits that differ between the chips.
 * MaxLaneClockKhz: The highest clock for which the PHY code has settings of its
 *                  output lanes (g_laneRows in hdmi5.c and hdmi6.c), as far as
 *                  this driver uses them. Raise it together with those rows.
 * MaxWidth: Pixels of one line in the output buffer of the scaler
 *           (HVS5_COB_LINE_WIDTH and HVS6_COB_LINE_WIDTH).
 * HorizontalStep: Every horizontal value must be a multiple of this
 *                 (PV2_PIXELS_PER_CLOCK and PV0_PIXELS_PER_CLOCK).
 */
struct __ChipLimits {
    enum BcmDisplaySoC SoC;
    uint32_t           MaxLaneClockKhz;
    uint32_t           MaxWidth;
    uint32_t           HorizontalStep;
};

static const struct __ChipLimits g_chipLimits[] = {
    { BcmDisplaySoCBcm2711, 297000U, 4096U, 2U },
    { BcmDisplaySoCBcm2712, 297000U, 3840U, 1U }
};

static const struct __ChipLimits*
__FindChipLimits(
    _In_ enum BcmDisplaySoC soc)
{
    for (uint32_t i = 0; i < sizeof(g_chipLimits) / sizeof(g_chipLimits[0]); i++) {
        if (g_chipLimits[i].SoC == soc) {
            return &g_chipLimits[i];
        }
    }
    return NULL;
}

static bool
__InRange(
    _In_ uint32_t value,
    _In_ uint32_t max)
{
    return value != 0 && value <= max;
}

static bool
__FitsFields(
    _In_ const EdidTiming_t* timing)
{
    return __InRange(timing->HFrontPorch, __MAX_H_FRONT_PORCH) &&
           __InRange(timing->HSyncWidth, __MAX_H_SYNC_WIDTH) &&
           __InRange(timing->HBackPorch, __MAX_H_BACK_PORCH) &&
           __InRange(timing->VActive, __MAX_V_ACTIVE) &&
           __InRange(timing->VFrontPorch, __MAX_V_FRONT_PORCH) &&
           __InRange(timing->VSyncWidth, __MAX_V_SYNC_WIDTH) &&
           __InRange(timing->VBackPorch, __MAX_V_BACK_PORCH);
}

static bool
__IsMultiple(
    _In_ const EdidTiming_t* timing,
    _In_ uint32_t            step)
{
    return timing->HActive % step == 0 &&
           timing->HFrontPorch % step == 0 &&
           timing->HSyncWidth % step == 0 &&
           timing->HBackPorch % step == 0;
}

// Size of an image of this mode. display-common rounds the length of a line up
// to BCM_DISPLAY_STRIDE_ALIGNMENT.
static uint64_t
__ImageBytes(
    _In_ const EdidTiming_t* timing)
{
    uint64_t stride = (uint64_t)timing->HActive * __BYTES_PER_PIXEL;

    stride = (stride + BCM_DISPLAY_STRIDE_ALIGNMENT - 1U) / BCM_DISPLAY_STRIDE_ALIGNMENT;
    return stride * BCM_DISPLAY_STRIDE_ALIGNMENT * timing->VActive;
}

enum BcmDisplayLimit
BcmDisplayCheckTiming(
    _In_ enum BcmDisplaySoC  soc,
    _In_ const EdidTiming_t* timing,
    _In_ uint32_t            monitorMaxClockKhz)
{
    const struct __ChipLimits* chip = __FindChipLimits(soc);

    if (timing->Scan != EdidScanProgressive) {
        return BcmDisplayLimitInterlaced;
    }
    if (timing->PixelRepeat != 1U) {
        return BcmDisplayLimitPixelRepeat;
    }
    if (timing->PixelClockKhz < __MIN_CLOCK_KHZ) {
        return BcmDisplayLimitClockLow;
    }
    if (timing->PixelClockKhz > __MAX_CLOCK_KHZ) {
        return BcmDisplayLimitClockHigh;
    }

    // A chip without a row has no lane settings either.
    if (chip == NULL || timing->PixelClockKhz > chip->MaxLaneClockKhz) {
        return BcmDisplayLimitLanes;
    }
    if (monitorMaxClockKhz != 0 && timing->PixelClockKhz > monitorMaxClockKhz) {
        return BcmDisplayLimitMonitorClock;
    }
    if (!__IsMultiple(timing, chip->HorizontalStep)) {
        return BcmDisplayLimitOddWidth;
    }
    if (!__FitsFields(timing)) {
        return BcmDisplayLimitFields;
    }
    if (timing->HActive > chip->MaxWidth) {
        return BcmDisplayLimitWidth;
    }
    if (__ImageBytes(timing) > BCM_DISPLAY_MAX_IMAGE_BYTES) {
        return BcmDisplayLimitImageSize;
    }
    return BcmDisplayLimitNone;
}

const char*
BcmDisplayLimitText(
    _In_ enum BcmDisplayLimit limit)
{
    switch (limit) {
        case BcmDisplayLimitNone:
            return "none";
        case BcmDisplayLimitInterlaced:
            return "interlaced";
        case BcmDisplayLimitPixelRepeat:
            return "repeated pixels";
        case BcmDisplayLimitClockLow:
            return "clock below 25 MHz";
        case BcmDisplayLimitClockHigh:
            return "clock above 297 MHz";
        case BcmDisplayLimitLanes:
            return "no lane settings for the clock";
        case BcmDisplayLimitMonitorClock:
            return "clock above the monitor's highest";
        case BcmDisplayLimitOddWidth:
            return "odd horizontal value";
        case BcmDisplayLimitFields:
            return "timing outside the register fields";
        case BcmDisplayLimitWidth:
            return "line too long for the scaler";
        case BcmDisplayLimitImageSize:
            return "picture larger than an image";
    }
    return "unknown";
}

// The AVI packet has numbers for 4:3 and 16:9 only. Linux sends "none" for the
// wide shapes 64:27 and 256:135 as well.
static enum BcmDisplayShape
__ShapeFromEdid(
    _In_ enum EdidShape shape)
{
    switch (shape) {
        case EdidShape4To3:
            return BcmDisplayShape4To3;
        case EdidShape16To9:
            return BcmDisplayShape16To9;
        case EdidShapeOther:
        case EdidShape64To27:
        case EdidShape256To135:
            break;
    }
    return BcmDisplayShapeNone;
}

oserr_t
BcmDisplayTimingFromEdid(
    _In_  const EdidTiming_t*      timing,
    _Out_ struct BcmDisplayTiming* timingOut)
{
    if (timing->Scan != EdidScanProgressive || timing->PixelRepeat != 1U) {
        return OS_ENOTSUPPORTED;
    }

    memset(timingOut, 0, sizeof(struct BcmDisplayTiming));
    timingOut->HActive = timing->HActive;
    timingOut->HFrontPorch = timing->HFrontPorch;
    timingOut->HSyncWidth = timing->HSyncWidth;
    timingOut->HBackPorch = timing->HBackPorch;
    timingOut->VActive = timing->VActive;
    timingOut->VFrontPorch = timing->VFrontPorch;
    timingOut->VSyncWidth = timing->VSyncWidth;
    timingOut->VBackPorch = timing->VBackPorch;
    timingOut->PixelClockHz = (uint64_t)timing->PixelClockKhz * 1000ULL;
    timingOut->RefreshMillihertz = timing->RefreshMillihertz;

    // A mode with an HDMI video code is announced in the HDMI vendor packet, and
    // the AVI packet then has no code.
    timingOut->Vic = timing->HdmiVideoCode != 0 ? 0 : timing->VideoCode;
    timingOut->HdmiVideoCode = timing->HdmiVideoCode;
    timingOut->Shape = __ShapeFromEdid(timing->Shape);
    timingOut->HSyncPositive = timing->HSyncPositive;
    timingOut->VSyncPositive = timing->VSyncPositive;
    return OS_EOK;
}
