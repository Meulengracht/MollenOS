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
 * EDID parser
 * - An EDID is the data in which a monitor lists what it can show. It comes in
 *   blocks of 128 bytes, which the display driver reads over the cable.
 * - This library turns those blocks into a list of modes and a few facts about
 *   the monitor. It touches no hardware, allocates nothing and logs nothing.
 *   The caller logs the counters of EdidMonitor_t.
 * - The blocks come from a device outside the computer, so every length in
 *   them is checked before it is used.
 */

#ifndef __EDID_EDID_H__
#define __EDID_EDID_H__

#include <os/osdefs.h>
#include <stdbool.h>
#include <stdint.h>

// Size of one EDID block in bytes.
#define EDID_BLOCK_BYTES 128U

// The most blocks the library reads, block 0 included. Block 0 can announce
// 255 more, but monitors have one to three. Blocks past this limit are not
// asked for.
#define EDID_MAX_BLOCKS 8U

// The most modes a monitor keeps. More modes are left out and counted.
#define EDID_MAX_MODES 128U

// Size of the monitor name, with the final zero.
#define EDID_NAME_BYTES 14U

/**
 * Answer of the check of one block.
 * Ok: The block can be used.
 * BadHeader: More than two of the first eight bytes of block 0 are wrong, so
 *            this is probably no EDID at all.
 * BadChecksum: The sum of the 128 bytes is wrong. The block was damaged on its
 *              way, and reading it again may help.
 * BadVersion: Block 0 is of another EDID version than 1.
 */
enum EdidBlockCheck {
    EdidBlockOk = 0,
    EdidBlockBadHeader,
    EdidBlockBadChecksum,
    EdidBlockBadVersion
};

/**
 * How a monitor wants to be driven.
 * Dvi: Pixels only, without the packets that HDMI adds.
 * Hdmi: The EDID has the HDMI vendor block, so packets may be sent.
 */
enum EdidSignal {
    EdidSignalDvi = 0,
    EdidSignalHdmi
};

/**
 * The order in which the lines of a picture are sent.
 * Progressive: Every frame holds all lines.
 * Interlaced: Every other line is sent, in two fields for each frame.
 */
enum EdidScan {
    EdidScanProgressive = 0,
    EdidScanInterlaced
};

/**
 * Width to height of the picture as the viewer sees it. The pixels of old
 * television modes are not square, so this can differ from HActive to VActive.
 * Other: None of the shapes below, for example 16:10 or 5:4.
 */
enum EdidShape {
    EdidShapeOther = 0,
    EdidShape4To3,
    EdidShape16To9,
    EdidShape64To27,
    EdidShape256To135
};

/**
 * The part of the EDID a mode was found in first.
 * Detailed: A detailed timing, which holds all timing values itself.
 * VideoCode: A number of the CTA-861 list of television modes.
 * HdmiVideoCode: A number of the HDMI 1.4 list of four modes with 2160 lines,
 *                from the HDMI vendor block.
 * Standard: A standard timing, which is a size and a refresh rate.
 * Established: One bit that stands for one old mode.
 * Fallback: No EDID. The mode is from EdidGetFallback.
 */
enum EdidModeSource {
    EdidModeDetailed = 1,
    EdidModeVideoCode,
    EdidModeHdmiVideoCode,
    EdidModeStandard,
    EdidModeEstablished,
    EdidModeFallback
};

/**
 * @brief The full timing of one mode.
 * Horizontal values count pixels and vertical values count lines. A line (or a
 * frame) consists of the active part, the front porch, the sync pulse and the
 * back porch, in this order, and the total is the sum of the four.
 *
 * PixelClockKhz: Pixels for each second, divided by 1000.
 * RefreshMillihertz: Frames for each second times 1000, computed from the
 *                    clock and the totals. Fields for an interlaced mode.
 * VideoCode: The CTA-861 number of the mode, or 0 when it has none. It goes in
 *            the AVI packet, unless HdmiVideoCode is set.
 * HdmiVideoCode: The HDMI 1.4 number of the mode, 1 to 4, or 0 when it has
 *                none. An output must announce a mode that has one with this
 *                number in the HDMI vendor packet, and send 0 as the video code
 *                of the AVI packet, also when VideoCode is set.
 * PixelRepeat: How often each pixel is sent, 1 or 2. The clock on the cable is
 *              PixelClockKhz times this. Only four old television modes use 2.
 * Scan: For EdidScanInterlaced the vertical values cover both fields of a
 *       frame, and one of the lines of VBackPorch is the extra half line of
 *       each field.
 * Shape: The shape of the picture.
 * HSyncPositive, VSyncPositive: The sync signal is high during the pulse.
 */
typedef struct EdidTiming {
    uint32_t       HActive;
    uint32_t       HFrontPorch;
    uint32_t       HSyncWidth;
    uint32_t       HBackPorch;
    uint32_t       HTotal;
    uint32_t       VActive;
    uint32_t       VFrontPorch;
    uint32_t       VSyncWidth;
    uint32_t       VBackPorch;
    uint32_t       VTotal;
    uint32_t       PixelClockKhz;
    uint32_t       RefreshMillihertz;
    uint8_t        VideoCode;
    uint8_t        HdmiVideoCode;
    uint8_t        PixelRepeat;
    enum EdidScan  Scan;
    enum EdidShape Shape;
    bool           HSyncPositive;
    bool           VSyncPositive;
} EdidTiming_t;

/**
 * @brief One mode of a monitor.
 * Preferred marks the one mode the monitor asks for: the first detailed timing
 * of block 0 that makes a picture. Before revision 4 of the EDID a bit of block
 * 0 says if that timing is preferred. Without the bit no mode has the mark.
 */
typedef struct EdidMode {
    EdidTiming_t        Timing;
    enum EdidModeSource Source;
    bool                Preferred;
} EdidMode_t;

/**
 * @brief What an EDID says about a monitor.
 * The structure takes about 8 KiB. Allocate it, as the stack of a job in a
 * module or service is only 16 KiB.
 *
 * Signal: DVI or HDMI.
 * HdmiVideoPart: The HDMI vendor block has the part about video, which holds the
 *                HDMI video codes. Such a monitor takes the HDMI vendor packet,
 *                and an output sends it in every mode, as Linux does.
 * MaxTmdsClockKhz: The highest clock on the cable the monitor takes, or 0 when
 *                  the EDID gives none.
 * Name: The name of the monitor for the log, or an empty string. Characters
 *       that cannot be printed are replaced with a question mark.
 * Modes, ModeCount: The modes, sorted as EdidParse describes. The list is not
 *                   filtered: it also holds modes that the display hardware
 *                   may not be able to show.
 *
 * The rest counts what was left out, so the caller can log it:
 * SkippedBlocks: Blocks of a kind the library does not read. A damaged block
 *                whose first byte is not that of a CTA block counts here too.
 * SkippedTimings: Detailed timings whose values make no picture, and timings
 *                 for stereo pictures.
 * SkippedVideoCodes: Video codes and HDMI video codes without an entry in the
 *                    tables: interlaced modes, clocks above 297 MHz and unknown
 *                    numbers.
 * SkippedMonitorModes: Standard and established timings without an entry in
 *                      the table of standard monitor modes.
 * DroppedModes: Modes that found the list full.
 *
 * DamagedBlocks counts CTA blocks with a wrong checksum. They are read all the
 * same, so a wrong mode can come from them.
 */
typedef struct EdidMonitor {
    enum EdidSignal Signal;
    bool            HdmiVideoPart;
    uint32_t        MaxTmdsClockKhz;
    char            Name[EDID_NAME_BYTES];
    uint32_t        ModeCount;
    EdidMode_t      Modes[EDID_MAX_MODES];
    uint32_t        SkippedBlocks;
    uint32_t        SkippedTimings;
    uint32_t        SkippedVideoCodes;
    uint32_t        SkippedMonitorModes;
    uint32_t        DroppedModes;
    uint32_t        DamagedBlocks;
} EdidMonitor_t;

/**
 * @brief Checks block 0 and tells how many blocks to read.
 * A block 0 with up to two wrong bytes in its header is accepted, as Linux
 * does. The checksum is then taken with the right header bytes.
 *
 * @param block The 128 bytes of block 0.
 * @param blockCountOut Receives the number of blocks to read, block 0
 *                      included, at most EDID_MAX_BLOCKS. 0 when the block is
 *                      not EdidBlockOk.
 * @return EdidBlockOk, or what is wrong with the block.
 */
__EXTERN enum EdidBlockCheck
EdidCheckBaseBlock(
    _In_  const uint8_t block[EDID_BLOCK_BYTES],
    _Out_ uint32_t*     blockCountOut);

/**
 * @brief Checks the checksum of a block after block 0, so that the caller can
 * read a damaged block again. EdidParse uses a CTA block that stays damaged,
 * so the caller hands it over as it is.
 *
 * @param block The 128 bytes of the block.
 * @return EdidBlockOk or EdidBlockBadChecksum.
 */
__EXTERN enum EdidBlockCheck
EdidCheckExtensionBlock(
    _In_ const uint8_t block[EDID_BLOCK_BYTES]);

/**
 * @brief Returns a short text for the log, for example "bad checksum".
 */
__EXTERN const char*
EdidBlockCheckText(
    _In_ enum EdidBlockCheck check);

/**
 * @brief Reads the blocks of an EDID into a list of modes and facts.
 *
 * The modes come from these parts, in this order: detailed timings, video codes
 * and HDMI video codes, standard timings, established timings. Modes with the
 * same timing values appear once. The first one found stays. If it has no code
 * yet, it takes over the codes and the shape of the other. If it has one, it
 * takes over a code it lacks only when both have the same shape. A standard
 * timing is also left out when a mode of
 * the same size and the same refresh rate (in whole Hz) is there already. It
 * names no timing values, and those of the monitor's own mode are better.
 *
 * The order of the list, with the first difference deciding:
 * 1. The preferred mode comes first.
 * 2. More pixels (HActive times VActive) before fewer.
 * 3. A higher refresh rate before a lower one, compared in mHz.
 * 4. A higher pixel clock before a lower one.
 * 5. The order in which the modes were found.
 *
 * Steps 1 to 4 are the order of Linux, which compares whole Hz in step 3.
 *
 * @param blocks The blocks one after the other, starting with block 0. Must be
 *               readable for blockCount times 128 bytes.
 * @param blockCount Number of blocks. Can be smaller than what block 0
 *                   announces. Blocks it does not announce are not read, and
 *                   neither are blocks past EDID_MAX_BLOCKS.
 * @param monitorOut Receives the result. Its old content is lost, also on
 *                   failure. ModeCount can be 0 on success.
 * @return OS_EOK on success, OS_EINVALPARAMS for a missing pointer or no
 *         blocks, or OS_EPROTOCOL when block 0 is not valid.
 */
__EXTERN oserr_t
EdidParse(
    _In_  const uint8_t* blocks,
    _In_  uint32_t       blockCount,
    _Out_ EdidMonitor_t* monitorOut);

/**
 * @brief Fills in the modes to offer when there is no monitor, or a monitor
 * without a usable EDID: 1024x768, 800x600 and 640x480 at 60 Hz, sorted as
 * above. None is preferred, and the signal is DVI.
 *
 * @param monitorOut Receives the result. Its old content is lost.
 * @return OS_EOK on success, or OS_EINVALPARAMS for a missing pointer.
 */
__EXTERN oserr_t
EdidGetFallback(
    _Out_ EdidMonitor_t* monitorOut);

/** @brief Returns the name of a mode's source for the log, "video code" for example. */
__EXTERN const char*
EdidModeSourceText(
    _In_ enum EdidModeSource source);

#endif //!__EDID_EDID_H__
