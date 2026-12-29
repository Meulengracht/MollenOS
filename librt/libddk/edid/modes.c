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
 * The mode list of the EDID parser: building timings from the tables, adding
 * modes, finding modes that are there already, video codes and sorting.
 */

#include "private.h"
#include <string.h>

// Two clocks closer than this (in kHz) are the same clock. A detailed timing
// gives its clock in steps of 10 kHz, so 25175 kHz arrives as 25170 or 25180.
#define __SAME_CLOCK_KHZ 10U

// Codes above 64 came with HDMI 2.0. A monitor gets such a code only when it
// listed the code itself, as an older one does not know them.
#define __LAST_OLD_VIDEO_CODE 64U

// Room when a width and height are compared with a shape, in percent.
// 1366x768 is meant to be 16:9 and is 0.05 percent off.
#define __SHAPE_ROOM_PERCENT 2U

static const struct {
    enum EdidShape Shape;
    uint32_t       Width;
    uint32_t       Height;
} g_shapes[] = {
    { EdidShape4To3, 4U, 3U },
    { EdidShape16To9, 16U, 9U },
    { EdidShape64To27, 64U, 27U },
    { EdidShape256To135, 256U, 135U }
};

static uint32_t
__Difference(
    _In_ uint32_t left,
    _In_ uint32_t right)
{
    return left > right ? left - right : right - left;
}

static uint32_t
__WholeHz(
    _In_ uint32_t millihertz)
{
    return (millihertz + 500U) / 1000U;
}

enum EdidShape
EdidShapeFromSize(
    _In_ uint32_t width,
    _In_ uint32_t height)
{
    if (width == 0 || height == 0) {
        return EdidShapeOther;
    }

    for (uint32_t i = 0; i < sizeof(g_shapes) / sizeof(g_shapes[0]); i++) {
        // width / height equals Width / Height when both products are equal.
        uint32_t given = width * g_shapes[i].Height;
        uint32_t shape = height * g_shapes[i].Width;

        if (__Difference(given, shape) * 100U <= shape * __SHAPE_ROOM_PERCENT) {
            return g_shapes[i].Shape;
        }
    }
    return EdidShapeOther;
}

void
EdidTimingComplete(
    _InOut_ EdidTiming_t* timing)
{
    uint64_t pixels;
    uint64_t rate;

    timing->HTotal = timing->HActive + timing->HFrontPorch + timing->HSyncWidth + timing->HBackPorch;
    timing->VTotal = timing->VActive + timing->VFrontPorch + timing->VSyncWidth + timing->VBackPorch;

    // kHz times 1000 gives Hz, and times 1000 again gives the rate in mHz. An
    // interlaced mode sends two fields for each frame.
    pixels = (uint64_t)timing->HTotal * timing->VTotal;
    rate = (uint64_t)timing->PixelClockKhz * 1000000ULL;
    if (timing->Scan == EdidScanInterlaced) {
        rate *= 2U;
    }
    timing->RefreshMillihertz = (uint32_t)((rate + pixels / 2U) / pixels);
}

static void
__TimingFromTable(
    _In_  const struct EdidTableTiming* values,
    _Out_ EdidTiming_t*                 timingOut)
{
    memset(timingOut, 0, sizeof(EdidTiming_t));
    timingOut->HActive = values->HActive;
    timingOut->HFrontPorch = values->HFrontPorch;
    timingOut->HSyncWidth = values->HSyncWidth;
    timingOut->HBackPorch = values->HBackPorch;
    timingOut->VActive = values->VActive;
    timingOut->VFrontPorch = values->VFrontPorch;
    timingOut->VSyncWidth = values->VSyncWidth;
    timingOut->VBackPorch = values->VBackPorch;
    timingOut->PixelClockKhz = values->PixelClockKhz;
    timingOut->PixelRepeat = 1U;
    timingOut->Scan = EdidScanProgressive;
    timingOut->HSyncPositive = values->HSyncPositive;
    timingOut->VSyncPositive = values->VSyncPositive;
    EdidTimingComplete(timingOut);
}

void
EdidTimingFromVideoCode(
    _In_  const struct EdidVideoCode* row,
    _Out_ EdidTiming_t*               timingOut)
{
    __TimingFromTable(&row->Timing, timingOut);
    timingOut->VideoCode = row->Code;
    timingOut->PixelRepeat = row->PixelRepeat;
    timingOut->Shape = row->Shape;
}

bool
EdidTimingFromHdmiVideoCode(
    _In_  uint8_t       number,
    _Out_ EdidTiming_t* timingOut)
{
    const struct EdidVideoCode* row;

    if (number == 0 || number > EDID_HDMI_VIDEO_CODE_COUNT) {
        return false;
    }
    row = EdidFindVideoCode(g_edidHdmiVideoCodes[number - 1U]);
    if (row == NULL) {
        return false;
    }
    EdidTimingFromVideoCode(row, timingOut);
    timingOut->VideoCode = 0;
    timingOut->HdmiVideoCode = number;
    return true;
}

void
EdidTimingFromMonitorMode(
    _In_  const struct EdidMonitorMode* row,
    _Out_ EdidTiming_t*                 timingOut)
{
    __TimingFromTable(&row->Timing, timingOut);
    timingOut->Shape = EdidShapeFromSize(timingOut->HActive, timingOut->VActive);
}

// Compares everything but the clock and what follows from it.
static bool
__SameLayout(
    _In_ const EdidTiming_t* left,
    _In_ const EdidTiming_t* right)
{
    return left->HActive == right->HActive &&
           left->HFrontPorch == right->HFrontPorch &&
           left->HSyncWidth == right->HSyncWidth &&
           left->HBackPorch == right->HBackPorch &&
           left->VActive == right->VActive &&
           left->VFrontPorch == right->VFrontPorch &&
           left->VSyncWidth == right->VSyncWidth &&
           left->VBackPorch == right->VBackPorch &&
           left->PixelRepeat == right->PixelRepeat &&
           left->Scan == right->Scan &&
           left->HSyncPositive == right->HSyncPositive &&
           left->VSyncPositive == right->VSyncPositive;
}

static bool
__SameClock(
    _In_ uint32_t leftKhz,
    _In_ uint32_t rightKhz)
{
    return __Difference(leftKhz, rightKhz) < __SAME_CLOCK_KHZ;
}

// Hands the codes of a duplicate to the mode that stays. Two codes can stand for
// the same timing with another shape, and the one the monitor listed first
// stays. So a mode with a code takes only codes of its own shape.
static void
__MergeCodes(
    _InOut_ EdidTiming_t*       timing,
    _In_    const EdidTiming_t* duplicate)
{
    if (duplicate->VideoCode == 0 && duplicate->HdmiVideoCode == 0) {
        return;
    }
    if (timing->VideoCode == 0 && timing->HdmiVideoCode == 0) {
        timing->Shape = duplicate->Shape;
    }
    if (timing->Shape != duplicate->Shape) {
        return;
    }
    if (timing->VideoCode == 0) {
        timing->VideoCode = duplicate->VideoCode;
    }
    if (timing->HdmiVideoCode == 0) {
        timing->HdmiVideoCode = duplicate->HdmiVideoCode;
    }
}

void
EdidModesAdd(
    _InOut_ EdidMonitor_t*      monitor,
    _In_    const EdidTiming_t* timing,
    _In_    enum EdidModeSource source,
    _In_    bool                preferred)
{
    EdidMode_t* mode;

    for (uint32_t i = 0; i < monitor->ModeCount; i++) {
        mode = &monitor->Modes[i];
        if (!__SameLayout(&mode->Timing, timing) ||
            !__SameClock(mode->Timing.PixelClockKhz, timing->PixelClockKhz)) {
            continue;
        }

        __MergeCodes(&mode->Timing, timing);
        mode->Preferred = mode->Preferred || preferred;
        return;
    }

    if (monitor->ModeCount == EDID_MAX_MODES) {
        monitor->DroppedModes++;
        return;
    }

    mode = &monitor->Modes[monitor->ModeCount];
    mode->Timing = *timing;
    mode->Source = source;
    mode->Preferred = preferred;
    monitor->ModeCount++;
}

bool
EdidModesHasSize(
    _In_ const EdidMonitor_t* monitor,
    _In_ uint32_t             width,
    _In_ uint32_t             height,
    _In_ uint32_t             refreshHz)
{
    for (uint32_t i = 0; i < monitor->ModeCount; i++) {
        const EdidTiming_t* timing = &monitor->Modes[i].Timing;

        if (timing->HActive == width && timing->VActive == height &&
            timing->Scan == EdidScanProgressive &&
            __WholeHz(timing->RefreshMillihertz) == refreshHz) {
            return true;
        }
    }
    return false;
}

// Television modes at 24, 30, 60, 120 and 240 Hz exist at two clocks: the full
// rate, and the rate divided by 1.001 from the days of analog television
// (59.94 Hz). Both have the same video code. The table holds the slower one for
// modes of 240 and 480 lines and the faster one for the others.
static uint32_t
__OtherClock(
    _In_ const EdidTiming_t* timing)
{
    if (__WholeHz(timing->RefreshMillihertz) % 6U != 0) {
        return timing->PixelClockKhz;
    }
    if (timing->VActive == 240U || timing->VActive == 480U) {
        return (uint32_t)(((uint64_t)timing->PixelClockKhz * 1001U + 500U) / 1000U);
    }
    return (uint32_t)(((uint64_t)timing->PixelClockKhz * 1000U + 500U) / 1001U);
}

// Compares a timing with a table mode, whose clock can be either of its two.
static bool
__IsTelevisionMode(
    _In_ const EdidTiming_t* timing,
    _In_ const EdidTiming_t* tableMode)
{
    return __SameLayout(timing, tableMode) &&
           (__SameClock(timing->PixelClockKhz, tableMode->PixelClockKhz) ||
            __SameClock(timing->PixelClockKhz, __OtherClock(tableMode)));
}

// Finds the video code of a timing. Two codes can have the same timing values
// and another shape. The code with the shape of the mode wins, and the first
// one when none has it.
static const struct EdidVideoCode*
__FindCodeOfTiming(
    _In_ const EdidTiming_t* timing)
{
    const struct EdidVideoCode* first = NULL;
    EdidTiming_t                candidate;

    for (uint32_t i = 0; i < g_edidVideoCodeCount; i++) {
        const struct EdidVideoCode* row = &g_edidVideoCodes[i];

        if (row->Code > __LAST_OLD_VIDEO_CODE) {
            break;
        }

        EdidTimingFromVideoCode(row, &candidate);
        if (!__IsTelevisionMode(timing, &candidate)) {
            continue;
        }
        if (row->Shape == timing->Shape) {
            return row;
        }
        if (first == NULL) {
            first = row;
        }
    }
    return first;
}

// Finds the HDMI video code of a timing, or returns 0. The shape must be the
// same, as video codes 103 to 105 have the timings of three of the four modes
// with another shape.
static uint8_t
__FindHdmiCodeOfTiming(
    _In_ const EdidTiming_t* timing)
{
    EdidTiming_t candidate;

    for (uint8_t number = 1; EdidTimingFromHdmiVideoCode(number, &candidate); number++) {
        if (timing->Shape == candidate.Shape && __IsTelevisionMode(timing, &candidate)) {
            return number;
        }
    }
    return 0;
}

void
EdidModesSetVideoCodes(
    _InOut_ EdidMonitor_t* monitor,
    _In_    bool           hdmiCodes)
{
    for (uint32_t i = 0; i < monitor->ModeCount; i++) {
        EdidTiming_t*               timing = &monitor->Modes[i].Timing;
        const struct EdidVideoCode* row;

        if (hdmiCodes && timing->HdmiVideoCode == 0) {
            timing->HdmiVideoCode = __FindHdmiCodeOfTiming(timing);
        }
        if (timing->VideoCode != 0) {
            continue;
        }
        row = __FindCodeOfTiming(timing);
        if (row != NULL) {
            timing->VideoCode = row->Code;
            timing->Shape = row->Shape;
        }
    }
}

// Tells if left must stand before right. Modes that are equal in all four steps
// answer false both ways, so the sort leaves them in the order they have.
static bool
__ComesBefore(
    _In_ const EdidMode_t* left,
    _In_ const EdidMode_t* right)
{
    uint32_t leftPixels = left->Timing.HActive * left->Timing.VActive;
    uint32_t rightPixels = right->Timing.HActive * right->Timing.VActive;

    if (left->Preferred != right->Preferred) {
        return left->Preferred;
    }
    if (leftPixels != rightPixels) {
        return leftPixels > rightPixels;
    }
    if (left->Timing.RefreshMillihertz != right->Timing.RefreshMillihertz) {
        return left->Timing.RefreshMillihertz > right->Timing.RefreshMillihertz;
    }
    return left->Timing.PixelClockKhz > right->Timing.PixelClockKhz;
}

void
EdidModesSort(
    _InOut_ EdidMonitor_t* monitor)
{
    // Insertion sort. The list has at most EDID_MAX_MODES entries, and the
    // order of equal modes must stay.
    for (uint32_t i = 1; i < monitor->ModeCount; i++) {
        EdidMode_t mode = monitor->Modes[i];
        uint32_t   position = i;

        while (position > 0 && __ComesBefore(&mode, &monitor->Modes[position - 1U])) {
            monitor->Modes[position] = monitor->Modes[position - 1U];
            position--;
        }
        monitor->Modes[position] = mode;
    }
}
