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
 * EDID parser, internal part: the tables of tables.c and the mode list of
 * modes.c. The host tests read the tables through this header.
 */

#ifndef __EDID_PRIVATE_H__
#define __EDID_PRIVATE_H__

#include <ddk/edid/edid.h>

// Numbers of the four monitor modes that the established timings can name and
// that the VESA list does not have. The VESA list ends at 0x58, so these
// cannot meet one of its numbers.
#define EDID_MONITOR_MODE_640X480_67 0xF0U
#define EDID_MONITOR_MODE_720X400_70 0xF1U
#define EDID_MONITOR_MODE_720X400_88 0xF2U
#define EDID_MONITOR_MODE_832X624_75 0xF3U

// Numbers of the VESA list for the three fallback modes, all at 60 Hz.
#define EDID_MONITOR_MODE_640X480_60  0x04U
#define EDID_MONITOR_MODE_800X600_60  0x09U
#define EDID_MONITOR_MODE_1024X768_60 0x10U

// In the tables of established timings: the bit stands for no mode of the
// table of monitor modes.
#define EDID_MONITOR_MODE_NONE 0U

// Bits of the established timings. Block 0 has two full bytes and the highest
// bit of a third. The descriptor has five full bytes and four bits.
#define EDID_ESTABLISHED_COUNT       17U
#define EDID_ESTABLISHED_THREE_COUNT 44U

/**
 * How long the pause between two lines is. Old tube monitors need a long one.
 * Normal: The full pause.
 * Reduced: The short pause of the VESA CVT formula. A standard timing gets
 *          such a mode only when the monitor says it takes short pauses.
 * ReducedOnly: VESA calls the mode reduced as well, but it has timing values
 *              of its own instead of those of the formula. It is used for
 *              every monitor when the table has no normal mode of its size and
 *              rate.
 */
enum EdidBlanking {
    EdidBlankingNormal = 0,
    EdidBlankingReduced,
    EdidBlankingReducedOnly
};

/**
 * @brief Timing values as the tables hold them. All vertical values of the
 * table modes count lines of a full frame, as no table mode is interlaced.
 */
struct EdidTableTiming {
    uint32_t PixelClockKhz;
    uint16_t HActive;
    uint16_t HFrontPorch;
    uint16_t HSyncWidth;
    uint16_t HBackPorch;
    uint16_t VActive;
    uint16_t VFrontPorch;
    uint16_t VSyncWidth;
    uint16_t VBackPorch;
    bool     HSyncPositive;
    bool     VSyncPositive;
};

/** @brief A television mode of CTA-861 with its video code. */
struct EdidVideoCode {
    uint8_t                Code;
    uint8_t                PixelRepeat;
    enum EdidShape         Shape;
    struct EdidTableTiming Timing;
};

/**
 * @brief A standard monitor mode.
 * Id: The number in the VESA DMT list, or an EDID_MONITOR_MODE_* above.
 * RefreshHz: The rate in the name of the mode, which a standard timing uses.
 *            The exact rate can be up to 1 Hz away from it.
 */
struct EdidMonitorMode {
    uint8_t                Id;
    uint8_t                RefreshHz;
    enum EdidBlanking      Blanking;
    struct EdidTableTiming Timing;
};

// The table of video codes, sorted by code.
extern const struct EdidVideoCode g_edidVideoCodes[];
extern const uint32_t             g_edidVideoCodeCount;

// The video code with the same timing for each HDMI video code. The first entry
// is for number 1.
#define EDID_HDMI_VIDEO_CODE_COUNT 4U
extern const uint8_t g_edidHdmiVideoCodes[EDID_HDMI_VIDEO_CODE_COUNT];

// The table of standard monitor modes, sorted by number.
extern const struct EdidMonitorMode g_edidMonitorModes[];
extern const uint32_t               g_edidMonitorModeCount;

// The monitor mode each established timing bit names, the highest bit of the
// first byte first. The first table is for block 0, the second for the
// descriptor "established timings III".
extern const uint8_t g_edidEstablished[EDID_ESTABLISHED_COUNT];
extern const uint8_t g_edidEstablishedThree[EDID_ESTABLISHED_THREE_COUNT];

/** @brief Finds a video code in the table, or returns NULL. */
__EXTERN const struct EdidVideoCode*
EdidFindVideoCode(
    _In_ uint8_t code);

/** @brief Finds a monitor mode by its number, or returns NULL. */
__EXTERN const struct EdidMonitorMode*
EdidFindMonitorMode(
    _In_ uint8_t id);

/** @brief Finds the first monitor mode of this size, rate and blanking, or returns NULL. */
__EXTERN const struct EdidMonitorMode*
EdidFindMonitorModeBySize(
    _In_ uint32_t          width,
    _In_ uint32_t          height,
    _In_ uint32_t          refreshHz,
    _In_ enum EdidBlanking blanking);

/** @brief Fills in a full timing from a row of the video code table. */
__EXTERN void
EdidTimingFromVideoCode(
    _In_  const struct EdidVideoCode* row,
    _Out_ EdidTiming_t*               timingOut);

/**
 * @brief Fills in a full timing from an HDMI video code. Its VideoCode is 0, as
 * the monitor did not list that one.
 * @return false when the number is not 1 to 4. timingOut is unchanged then.
 */
__EXTERN bool
EdidTimingFromHdmiVideoCode(
    _In_  uint8_t       number,
    _Out_ EdidTiming_t* timingOut);

/** @brief Fills in a full timing from a row of the monitor mode table. */
__EXTERN void
EdidTimingFromMonitorMode(
    _In_  const struct EdidMonitorMode* row,
    _Out_ EdidTiming_t*                 timingOut);

/**
 * @brief Computes both totals and the refresh rate of a timing whose other
 * values are set. The active size must not be 0.
 */
__EXTERN void
EdidTimingComplete(
    _InOut_ EdidTiming_t* timing);

/**
 * @brief Finds the shape of a width and a height, with 2 percent of room.
 * @return EdidShapeOther when no shape fits or a value is 0.
 */
__EXTERN enum EdidShape
EdidShapeFromSize(
    _In_ uint32_t width,
    _In_ uint32_t height);

/**
 * @brief Adds a mode to the list of a monitor. A mode with the same timing
 * values is merged as described at EdidParse. A mode that finds the list full
 * is counted in DroppedModes.
 */
__EXTERN void
EdidModesAdd(
    _InOut_ EdidMonitor_t*      monitor,
    _In_    const EdidTiming_t* timing,
    _In_    enum EdidModeSource source,
    _In_    bool                preferred);

/** @brief Tells if the list has a mode of this size and rate, in whole Hz. */
__EXTERN bool
EdidModesHasSize(
    _In_ const EdidMonitor_t* monitor,
    _In_ uint32_t             width,
    _In_ uint32_t             height,
    _In_ uint32_t             refreshHz);

/**
 * @brief Gives every mode without a video code the code of the television mode
 * it is, if any. An HDMI output must send the code of such a mode, also when
 * the monitor described it as a detailed timing.
 *
 * @param monitor Monitor whose modes to change.
 * @param hdmiCodes The monitor takes HDMI video codes. Modes that are one of
 *                  the four get their number too.
 */
__EXTERN void
EdidModesSetVideoCodes(
    _InOut_ EdidMonitor_t* monitor,
    _In_    bool           hdmiCodes);

/** @brief Sorts the list in the order described at EdidParse. */
__EXTERN void
EdidModesSort(
    _InOut_ EdidMonitor_t* monitor);

#endif //!__EDID_PRIVATE_H__
