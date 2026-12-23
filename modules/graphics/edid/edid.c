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
 * Reads the blocks of an EDID. The layout of block 0 is from the VESA E-EDID
 * standard, and that of the extension blocks from CTA-861.
 */

#include "private.h"
#include <string.h>

// Block 0, byte offsets.
#define __BASE_VERSION          18U
#define __BASE_REVISION         19U
#define __BASE_INPUT            20U
#define __BASE_FEATURES         24U
#define __BASE_ESTABLISHED      35U
#define __BASE_STANDARD         38U
#define __BASE_DESCRIPTORS      54U
#define __BASE_EXTENSION_COUNT  126U

#define __HEADER_BYTES          8U
#define __HEADER_MIN_RIGHT      6U    // Two of the eight header bytes may be wrong.
#define __BASE_STANDARD_COUNT   8U
#define __BASE_DESCRIPTOR_COUNT 4U
#define __INPUT_DIGITAL         0x80U // __BASE_INPUT: the monitor has a digital input.
#define __FEATURE_PREFERRED     0x02U // __BASE_FEATURES: the first detailed timing is preferred.

// A descriptor has 18 bytes. With a pixel clock (bytes 0 and 1) it is a
// detailed timing. With a clock of 0, byte 3 says what it holds, and the
// content starts at byte 5.
#define __DESCRIPTOR_BYTES       18U
#define __DESCRIPTOR_TAG         3U
#define __DESCRIPTOR_CONTENT     5U
#define __TAG_NAME               0xFCU
#define __TAG_LIMITS             0xFDU
#define __TAG_STANDARD           0xFAU
#define __TAG_ESTABLISHED_THREE  0xF7U
#define __DESCRIPTOR_STANDARD_COUNT 6U

// "Established timings III" has a version number at byte 5, then the bits.
#define __ESTABLISHED_THREE_BITS 6U

// "Display range limits": byte 10 says which formula the monitor follows, and
// for CVT byte 15 says if it takes the short pause between lines.
#define __LIMITS_FORMULA         10U
#define __LIMITS_FORMULA_CVT     0x04U
#define __LIMITS_CVT_FLAGS       15U
#define __LIMITS_CVT_REDUCED     0x10U

// Detailed timing. Clocks count 10 kHz.
#define __DETAILED_CLOCK_KHZ     10U
#define __DETAILED_MIN_ACTIVE    64U   // Smaller sizes are taken as damage, as in Linux.
#define __DETAILED_FLAGS         17U
#define __DETAILED_INTERLACED    0x80U
#define __DETAILED_STEREO        0x60U
#define __DETAILED_VSYNC_HIGH    0x04U
#define __DETAILED_HSYNC_HIGH    0x02U

// Standard timing: two bytes. The width is (first byte + 31) * 8. The second
// byte has the shape in its two high bits and the refresh rate minus 60 below.
#define __STANDARD_BYTES         2U
#define __STANDARD_RATE_MASK     0x3FU
#define __STANDARD_RATE_BASE     60U
#define __STANDARD_SHAPE_SHIFT   6U

// CTA extension block. Byte 2 is the offset of the first detailed timing. The
// data blocks lie between byte 4 and that offset.
#define __EXTENSION_TAG_CTA      0x02U
#define __EXTENSION_TAG_MAP      0xF0U // A list of the tags of the other blocks.
#define __CTA_REVISION           1U
#define __CTA_DETAILED_OFFSET    2U
#define __CTA_DATA_START         4U
#define __CTA_DATA_REVISION      3U    // Data blocks came with revision 3.
#define __CTA_LAST_BYTE          127U  // The checksum.

// CTA data block: one byte with the kind (3 bits) and the length (5 bits) of
// what follows it.
#define __DATA_LENGTH_MASK       0x1FU
#define __DATA_KIND_SHIFT        5U
#define __DATA_KIND_VIDEO        2U
#define __DATA_KIND_VENDOR       3U

// Vendor data block. The first three bytes name the maker, lowest byte first.
// Clocks count 5 MHz.
#define __VENDOR_ID_BYTES        3U
#define __VENDOR_HDMI            0x000C03U
#define __VENDOR_HDMI_MIN_LENGTH 5U
#define __VENDOR_HDMI_CLOCK      6U
#define __VENDOR_HDMI_FLAGS      7U
#define __VENDOR_HDMI_FORUM      0xC45DD8U
#define __VENDOR_FORUM_CLOCK     4U
#define __VENDOR_CLOCK_KHZ       5000U

// HDMI vendor block, from byte 7 (__VENDOR_HDMI_FLAGS) on. Two flags say if
// latency values follow, two bytes for progressive modes and two more for
// interlaced ones. After them come a byte about 3D pictures, a byte whose three
// high bits count the HDMI video codes, and the codes. The flag for video says
// if these last parts are there.
#define __HDMI_FLAG_LATENCY            0x80U
#define __HDMI_FLAG_LATENCY_INTERLACED 0x40U
#define __HDMI_FLAG_VIDEO              0x20U
#define __HDMI_LATENCY_BYTES           2U
#define __HDMI_CODE_COUNT_SHIFT        5U

static const uint8_t g_header[__HEADER_BYTES] = {
    0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00
};

/**
 * What the parser works on.
 * Blocks: Block 0 and the CTA blocks, in the order of the EDID.
 * ReducedBlanking: The monitor says it takes modes with a short pause between
 *                  lines.
 * PreferredWanted: The next detailed timing of block 0 is the preferred mode.
 * HdmiCodes: The HDMI vendor block has the part with the HDMI video codes, so
 *            the monitor takes them.
 */
struct __Parser {
    const uint8_t* Blocks[EDID_MAX_BLOCKS];
    uint32_t       BlockCount;
    uint8_t        Revision;
    bool           ReducedBlanking;
    bool           PreferredWanted;
    bool           HdmiCodes;
    EdidMonitor_t* Monitor;
};

/** A step of the parser that looks at every descriptor of every block. */
typedef void (*__DescriptorReader)(
    _InOut_ struct __Parser* parser,
    _In_    uint32_t         blockIndex,
    _In_    const uint8_t*   descriptor);

static uint32_t
__SumBytes(
    _In_ const uint8_t* bytes,
    _In_ uint32_t       count)
{
    uint32_t sum = 0;

    for (uint32_t i = 0; i < count; i++) {
        sum += bytes[i];
    }
    return sum;
}

enum EdidBlockCheck
EdidCheckBaseBlock(
    _In_  const uint8_t block[EDID_BLOCK_BYTES],
    _Out_ uint32_t*     blockCountOut)
{
    uint32_t right = 0;
    uint32_t sum;

    *blockCountOut = 0;
    for (uint32_t i = 0; i < __HEADER_BYTES; i++) {
        if (block[i] == g_header[i]) {
            right++;
        }
    }
    if (right < __HEADER_MIN_RIGHT) {
        return EdidBlockBadHeader;
    }

    // The header is known, so its damaged bytes are replaced in the sum. The
    // rest of the block must be undamaged.
    sum = __SumBytes(g_header, __HEADER_BYTES);
    sum += __SumBytes(&block[__HEADER_BYTES], EDID_BLOCK_BYTES - __HEADER_BYTES);
    if ((sum & 0xFFU) != 0) {
        return EdidBlockBadChecksum;
    }
    if (block[__BASE_VERSION] != 1U) {
        return EdidBlockBadVersion;
    }

    *blockCountOut = 1U + block[__BASE_EXTENSION_COUNT];
    if (*blockCountOut > EDID_MAX_BLOCKS) {
        *blockCountOut = EDID_MAX_BLOCKS;
    }
    return EdidBlockOk;
}

enum EdidBlockCheck
EdidCheckExtensionBlock(
    _In_ const uint8_t block[EDID_BLOCK_BYTES])
{
    if ((__SumBytes(block, EDID_BLOCK_BYTES) & 0xFFU) != 0) {
        return EdidBlockBadChecksum;
    }
    return EdidBlockOk;
}

const char*
EdidBlockCheckText(
    _In_ enum EdidBlockCheck check)
{
    switch (check) {
        case EdidBlockOk:
            return "ok";
        case EdidBlockBadHeader:
            return "bad header";
        case EdidBlockBadChecksum:
            return "bad checksum";
        case EdidBlockBadVersion:
            return "bad version";
    }
    return "unknown";
}

const char*
EdidModeSourceText(
    _In_ enum EdidModeSource source)
{
    switch (source) {
        case EdidModeDetailed:
            return "detailed timing";
        case EdidModeVideoCode:
            return "video code";
        case EdidModeHdmiVideoCode:
            return "HDMI video code";
        case EdidModeStandard:
            return "standard timing";
        case EdidModeEstablished:
            return "established timing";
        case EdidModeFallback:
            return "fallback";
    }
    return "unknown";
}

static bool
__IsDetailedTiming(
    _In_ const uint8_t* descriptor)
{
    return descriptor[0] != 0 || descriptor[1] != 0;
}

static bool
__HasTag(
    _In_ const uint8_t* descriptor,
    _In_ uint8_t        tag)
{
    return !__IsDetailedTiming(descriptor) && descriptor[__DESCRIPTOR_TAG] == tag;
}

// Collects the blocks to read. Block 0 has been checked. A CTA block with a
// wrong checksum is used, as in Linux: some HDMI switches change the block and
// not its checksum. Nothing in it is trusted more than in a good block. Any
// other block is counted, and the blocks after it are still read.
static void
__CollectBlocks(
    _InOut_ struct __Parser* parser,
    _In_    const uint8_t*   blocks,
    _In_    uint32_t         blockCount)
{
    parser->Blocks[0] = blocks;
    parser->BlockCount = 1U;

    for (uint32_t i = 1; i < blockCount; i++) {
        const uint8_t* block = &blocks[i * EDID_BLOCK_BYTES];
        bool           damaged = EdidCheckExtensionBlock(block) != EdidBlockOk;

        if (block[0] == __EXTENSION_TAG_CTA) {
            if (damaged) {
                parser->Monitor->DamagedBlocks++;
            }
            parser->Blocks[parser->BlockCount] = block;
            parser->BlockCount++;
        } else if (damaged || block[0] != __EXTENSION_TAG_MAP) {
            parser->Monitor->SkippedBlocks++;
        }
    }
}

// Calls reader for every descriptor of all blocks. Block 0 has four. A CTA
// block has as many whole ones as fit between its offset and the checksum.
static void
__ForEachDescriptor(
    _InOut_ struct __Parser*   parser,
    _In_    __DescriptorReader reader)
{
    for (uint32_t i = 0; i < parser->BlockCount; i++) {
        const uint8_t* block = parser->Blocks[i];
        uint32_t       offset = __BASE_DESCRIPTORS;
        uint32_t       end = __BASE_DESCRIPTORS + __BASE_DESCRIPTOR_COUNT * __DESCRIPTOR_BYTES;

        if (i > 0) {
            // An offset below 4 says that the block has no detailed timings.
            offset = block[__CTA_DETAILED_OFFSET];
            end = __CTA_LAST_BYTE;
            if (offset < __CTA_DATA_START) {
                continue;
            }
        }
        for (; offset + __DESCRIPTOR_BYTES <= end; offset += __DESCRIPTOR_BYTES) {
            reader(parser, i, &block[offset]);
        }
    }
}

static void
__ReadName(
    _InOut_ EdidMonitor_t* monitor,
    _In_    const uint8_t* descriptor)
{
    const uint8_t* text = &descriptor[__DESCRIPTOR_CONTENT];
    uint32_t       length = 0;

    // The name has up to 13 characters. A shorter one ends with a line feed and
    // is filled up with spaces.
    while (length < EDID_NAME_BYTES - 1U && text[length] != '\n' && text[length] != 0) {
        monitor->Name[length] = (text[length] >= ' ' && text[length] <= '~') ? (char)text[length] : '?';
        length++;
    }
    while (length > 0 && monitor->Name[length - 1U] == ' ') {
        length--;
    }
    monitor->Name[length] = '\0';
}

// Reads the name and whether the monitor takes modes with short pauses. The
// standard timings need the second fact, so this step runs before them.
static void
__ReadFacts(
    _InOut_ struct __Parser* parser,
    _In_    uint32_t         blockIndex,
    _In_    const uint8_t*   descriptor)
{
    (void)blockIndex;

    if (__HasTag(descriptor, __TAG_NAME) && parser->Monitor->Name[0] == '\0') {
        __ReadName(parser->Monitor, descriptor);
    }
    if (__HasTag(descriptor, __TAG_LIMITS) && parser->Revision >= 4U &&
        descriptor[__LIMITS_FORMULA] == __LIMITS_FORMULA_CVT &&
        (descriptor[__LIMITS_CVT_FLAGS] & __LIMITS_CVT_REDUCED) != 0) {
        parser->ReducedBlanking = true;
    }
}

// Reads the 18 bytes of a detailed timing. Values of more than 8 bits have
// their low byte in one place and their high bits packed with others.
static bool
__DecodeDetailed(
    _In_  const uint8_t* bytes,
    _Out_ EdidTiming_t*  timingOut)
{
    uint32_t hBlank = bytes[3] | ((bytes[4] & 0x0FU) << 8);
    uint32_t vBlank = bytes[6] | ((bytes[7] & 0x0FU) << 8);
    uint32_t widthMm = bytes[12] | ((bytes[14] & 0xF0U) << 4);
    uint32_t heightMm = bytes[13] | ((bytes[14] & 0x0FU) << 8);

    memset(timingOut, 0, sizeof(EdidTiming_t));
    timingOut->PixelClockKhz = (bytes[0] | ((uint32_t)bytes[1] << 8)) * __DETAILED_CLOCK_KHZ;
    timingOut->PixelRepeat = 1U;
    timingOut->HActive = bytes[2] | ((bytes[4] & 0xF0U) << 4);
    timingOut->HFrontPorch = bytes[8] | ((bytes[11] & 0xC0U) << 2);
    timingOut->HSyncWidth = bytes[9] | ((bytes[11] & 0x30U) << 4);
    timingOut->VActive = bytes[5] | ((bytes[7] & 0xF0U) << 4);
    timingOut->VFrontPorch = (bytes[10] >> 4) | ((bytes[11] & 0x0CU) << 2);
    timingOut->VSyncWidth = (bytes[10] & 0x0FU) | ((bytes[11] & 0x03U) << 4);
    timingOut->HSyncPositive = (bytes[__DETAILED_FLAGS] & __DETAILED_HSYNC_HIGH) != 0;
    timingOut->VSyncPositive = (bytes[__DETAILED_FLAGS] & __DETAILED_VSYNC_HIGH) != 0;

    if (timingOut->HActive < __DETAILED_MIN_ACTIVE || timingOut->VActive < __DETAILED_MIN_ACTIVE ||
        timingOut->HSyncWidth == 0 || timingOut->VSyncWidth == 0 ||
        (bytes[__DETAILED_FLAGS] & __DETAILED_STEREO) != 0) {
        return false;
    }

    // The back porch is what the pause has left after the front porch and the
    // sync pulse. A pause too short for both makes no picture.
    if (timingOut->HFrontPorch + timingOut->HSyncWidth > hBlank ||
        timingOut->VFrontPorch + timingOut->VSyncWidth > vBlank) {
        return false;
    }
    timingOut->HBackPorch = hBlank - timingOut->HFrontPorch - timingOut->HSyncWidth;
    timingOut->VBackPorch = vBlank - timingOut->VFrontPorch - timingOut->VSyncWidth;

    // An interlaced timing counts the lines of one field. A frame has two
    // fields, and one line more, as each field ends in half a line.
    if ((bytes[__DETAILED_FLAGS] & __DETAILED_INTERLACED) != 0) {
        timingOut->Scan = EdidScanInterlaced;
        timingOut->VActive *= 2U;
        timingOut->VFrontPorch *= 2U;
        timingOut->VSyncWidth *= 2U;
        timingOut->VBackPorch = timingOut->VBackPorch * 2U + 1U;
    }

    // Pixels are square in all but the old television modes, whose width and
    // height make no known shape. The size of the picture in millimetres tells
    // the shape there.
    timingOut->Shape = EdidShapeFromSize(timingOut->HActive, timingOut->VActive);
    if (timingOut->Shape == EdidShapeOther) {
        timingOut->Shape = EdidShapeFromSize(widthMm, heightMm);
    }
    EdidTimingComplete(timingOut);
    return true;
}

static void
__ReadDetailed(
    _InOut_ struct __Parser* parser,
    _In_    uint32_t         blockIndex,
    _In_    const uint8_t*   descriptor)
{
    EdidTiming_t timing;
    bool         preferred;

    if (!__IsDetailedTiming(descriptor)) {
        return;
    }
    if (!__DecodeDetailed(descriptor, &timing)) {
        parser->Monitor->SkippedTimings++;
        return;
    }

    preferred = blockIndex == 0 && parser->PreferredWanted;
    if (preferred) {
        parser->PreferredWanted = false;
    }
    EdidModesAdd(parser->Monitor, &timing, EdidModeDetailed, preferred);
}

// Reads the list of video codes. Codes up to 64 have a mark in their highest bit
// that says the mode is native to the monitor. Codes from 65 use all bits.
static void
__ReadVideoCodes(
    _InOut_ EdidMonitor_t* monitor,
    _In_    const uint8_t* codes,
    _In_    uint32_t       count)
{
    for (uint32_t i = 0; i < count; i++) {
        const struct EdidVideoCode* row;
        EdidTiming_t                timing;
        uint8_t                     code = codes[i];

        if (code >= 129U && code <= 192U) {
            code &= 0x7FU;
        }
        row = EdidFindVideoCode(code);
        if (row == NULL) {
            monitor->SkippedVideoCodes++;
            continue;
        }
        EdidTimingFromVideoCode(row, &timing);
        EdidModesAdd(monitor, &timing, EdidModeVideoCode, false);
    }
}

// Reads the HDMI video codes behind the optional parts of the HDMI vendor block.
// The flags and the count come from the monitor. Each is only followed as far as
// the block goes, so a list that is cut short gives the codes that are there.
static void
__ReadHdmiVideoCodes(
    _InOut_ struct __Parser* parser,
    _In_    const uint8_t*   bytes,
    _In_    uint32_t         length)
{
    uint32_t offset = __VENDOR_HDMI_FLAGS + 1U;
    uint32_t count;
    uint8_t  flags;

    if (length <= __VENDOR_HDMI_FLAGS) {
        return;
    }
    flags = bytes[__VENDOR_HDMI_FLAGS];
    if ((flags & __HDMI_FLAG_VIDEO) == 0) {
        return;
    }
    parser->HdmiCodes = true;

    // The flag for interlaced modes counts only next to the other one.
    if ((flags & __HDMI_FLAG_LATENCY) != 0) {
        offset += __HDMI_LATENCY_BYTES;
        if ((flags & __HDMI_FLAG_LATENCY_INTERLACED) != 0) {
            offset += __HDMI_LATENCY_BYTES;
        }
    }

    // The byte about 3D pictures is not used.
    offset++;
    if (offset >= length) {
        return;
    }
    count = bytes[offset] >> __HDMI_CODE_COUNT_SHIFT;
    offset++;
    for (; count > 0 && offset < length; count--, offset++) {
        EdidTiming_t timing;

        if (!EdidTimingFromHdmiVideoCode(bytes[offset], &timing)) {
            parser->Monitor->SkippedVideoCodes++;
            continue;
        }
        EdidModesAdd(parser->Monitor, &timing, EdidModeHdmiVideoCode, false);
    }
}

// Reads the two vendor blocks that matter for the cable. The HDMI block makes
// the monitor an HDMI monitor. Clocks above 340 MHz stand in the block of the
// HDMI Forum, so the higher of the two counts.
static void
__ReadVendorBlock(
    _InOut_ struct __Parser* parser,
    _In_    const uint8_t*   bytes,
    _In_    uint32_t         length)
{
    EdidMonitor_t* monitor = parser->Monitor;
    uint32_t       vendor;
    uint32_t       clockKhz = 0;

    if (length < __VENDOR_ID_BYTES) {
        return;
    }

    vendor = bytes[0] | ((uint32_t)bytes[1] << 8) | ((uint32_t)bytes[2] << 16);
    if (vendor == __VENDOR_HDMI && length >= __VENDOR_HDMI_MIN_LENGTH) {
        monitor->Signal = EdidSignalHdmi;
        if (length > __VENDOR_HDMI_CLOCK) {
            clockKhz = bytes[__VENDOR_HDMI_CLOCK] * __VENDOR_CLOCK_KHZ;
        }
        __ReadHdmiVideoCodes(parser, bytes, length);
    } else if (vendor == __VENDOR_HDMI_FORUM && length > __VENDOR_FORUM_CLOCK) {
        clockKhz = bytes[__VENDOR_FORUM_CLOCK] * __VENDOR_CLOCK_KHZ;
    }
    if (clockKhz > monitor->MaxTmdsClockKhz) {
        monitor->MaxTmdsClockKhz = clockKhz;
    }
}

// Walks the data blocks of a CTA block. Each says its own length. A length that
// goes past the end of the data blocks ends the walk, as nothing after it can be
// trusted.
static void
__ReadDataBlocks(
    _InOut_ struct __Parser* parser,
    _In_    const uint8_t*   block)
{
    uint32_t offset = __CTA_DATA_START;
    uint32_t end = block[__CTA_DETAILED_OFFSET];

    if (block[__CTA_REVISION] < __CTA_DATA_REVISION || end > __CTA_LAST_BYTE) {
        return;
    }

    while (offset < end) {
        uint32_t       length = block[offset] & __DATA_LENGTH_MASK;
        uint32_t       kind = block[offset] >> __DATA_KIND_SHIFT;
        const uint8_t* content = &block[offset + 1U];

        if (length > end - offset - 1U) {
            return;
        }
        if (kind == __DATA_KIND_VIDEO) {
            __ReadVideoCodes(parser->Monitor, content, length);
        } else if (kind == __DATA_KIND_VENDOR) {
            __ReadVendorBlock(parser, content, length);
        }
        offset += 1U + length;
    }
}

// Looks a standard timing up. A monitor that takes short pauses gets the mode
// with the short pause when there is one, as in Linux.
static const struct EdidMonitorMode*
__FindStandardMode(
    _In_ const struct __Parser* parser,
    _In_ uint32_t               width,
    _In_ uint32_t               height,
    _In_ uint32_t               refreshHz)
{
    const struct EdidMonitorMode* row = NULL;

    if (parser->ReducedBlanking) {
        row = EdidFindMonitorModeBySize(width, height, refreshHz, EdidBlankingReduced);
    }
    if (row == NULL) {
        row = EdidFindMonitorModeBySize(width, height, refreshHz, EdidBlankingNormal);
    }
    if (row == NULL) {
        row = EdidFindMonitorModeBySize(width, height, refreshHz, EdidBlankingReducedOnly);
    }
    return row;
}

static void
__AddStandardTiming(
    _InOut_ struct __Parser* parser,
    _In_    const uint8_t*   bytes)
{
    const struct EdidMonitorMode* row;
    EdidTiming_t                  timing;
    uint32_t                      width = (bytes[0] + 31U) * 8U;
    uint32_t                      height;
    uint32_t                      refreshHz = (bytes[1] & __STANDARD_RATE_MASK) + __STANDARD_RATE_BASE;

    // Three pairs mark an unused entry. The standard has 01 01, and some
    // monitors use 00 00 or 20 20.
    if (bytes[0] == bytes[1] && (bytes[0] == 0x00U || bytes[0] == 0x01U || bytes[0] == 0x20U)) {
        return;
    }

    switch (bytes[1] >> __STANDARD_SHAPE_SHIFT) {
        case 0:
            // This value was 1:1 before revision 3 of the EDID.
            height = parser->Revision < 3U ? width : width * 10U / 16U;
            break;
        case 1:
            height = width * 3U / 4U;
            break;
        case 2:
            height = width * 4U / 5U;
            break;
        default:
            height = width * 9U / 16U;
            break;
    }

    // 1366 is not a multiple of 8, so monitors of 1366x768 name the nearest
    // size that a standard timing can hold. The table has the mode at 60 Hz only.
    if ((width == 1360U && height == 765U) || (width == 1368U && height == 769U)) {
        width = 1366U;
        height = 768U;
    }

    if (EdidModesHasSize(parser->Monitor, width, height, refreshHz)) {
        return;
    }
    row = __FindStandardMode(parser, width, height, refreshHz);
    if (row == NULL) {
        parser->Monitor->SkippedMonitorModes++;
        return;
    }
    EdidTimingFromMonitorMode(row, &timing);
    EdidModesAdd(parser->Monitor, &timing, EdidModeStandard, false);
}

static void
__ReadStandard(
    _InOut_ struct __Parser* parser,
    _In_    uint32_t         blockIndex,
    _In_    const uint8_t*   descriptor)
{
    (void)blockIndex;

    if (!__HasTag(descriptor, __TAG_STANDARD)) {
        return;
    }
    for (uint32_t i = 0; i < __DESCRIPTOR_STANDARD_COUNT; i++) {
        __AddStandardTiming(parser, &descriptor[__DESCRIPTOR_CONTENT + i * __STANDARD_BYTES]);
    }
}

// Adds the modes whose bits are set. The table starts with the highest bit of
// the first byte.
static void
__AddEstablished(
    _InOut_ EdidMonitor_t* monitor,
    _In_    const uint8_t* bits,
    _In_    const uint8_t* ids,
    _In_    uint32_t       count)
{
    for (uint32_t i = 0; i < count; i++) {
        const struct EdidMonitorMode* row;
        EdidTiming_t                  timing;

        if ((bits[i / 8U] & (0x80U >> (i % 8U))) == 0) {
            continue;
        }
        row = EdidFindMonitorMode(ids[i]);
        if (row == NULL) {
            monitor->SkippedMonitorModes++;
            continue;
        }
        EdidTimingFromMonitorMode(row, &timing);
        EdidModesAdd(monitor, &timing, EdidModeEstablished, false);
    }
}

static void
__ReadEstablishedThree(
    _InOut_ struct __Parser* parser,
    _In_    uint32_t         blockIndex,
    _In_    const uint8_t*   descriptor)
{
    (void)blockIndex;

    if (__HasTag(descriptor, __TAG_ESTABLISHED_THREE)) {
        __AddEstablished(parser->Monitor, &descriptor[__ESTABLISHED_THREE_BITS],
                         g_edidEstablishedThree, EDID_ESTABLISHED_THREE_COUNT);
    }
}

// Reads all modes. The order decides which modes are left out when the list is
// full, and which one stays of two with the same timing: the modes with the most
// information come first.
static void
__ReadModes(
    _InOut_ struct __Parser* parser)
{
    const uint8_t* base = parser->Blocks[0];

    __ForEachDescriptor(parser, __ReadDetailed);
    for (uint32_t i = 1; i < parser->BlockCount; i++) {
        __ReadDataBlocks(parser, parser->Blocks[i]);
    }
    for (uint32_t i = 0; i < __BASE_STANDARD_COUNT; i++) {
        __AddStandardTiming(parser, &base[__BASE_STANDARD + i * __STANDARD_BYTES]);
    }
    __ForEachDescriptor(parser, __ReadStandard);
    __AddEstablished(parser->Monitor, &base[__BASE_ESTABLISHED], g_edidEstablished, EDID_ESTABLISHED_COUNT);
    __ForEachDescriptor(parser, __ReadEstablishedThree);
}

oserr_t
EdidParse(
    _In_  const uint8_t* blocks,
    _In_  uint32_t       blockCount,
    _Out_ EdidMonitor_t* monitorOut)
{
    struct __Parser parser;
    uint32_t        announced;

    if (monitorOut == NULL) {
        return OS_EINVALPARAMS;
    }
    memset(monitorOut, 0, sizeof(EdidMonitor_t));
    if (blocks == NULL || blockCount == 0) {
        return OS_EINVALPARAMS;
    }
    if (EdidCheckBaseBlock(blocks, &announced) != EdidBlockOk) {
        return OS_EPROTOCOL;
    }

    memset(&parser, 0, sizeof(parser));
    parser.Monitor = monitorOut;
    parser.Revision = blocks[__BASE_REVISION];

    // Before revision 4 an EDID cannot say if the monitor takes short pauses.
    // Linux takes every digital monitor of that time as one that does.
    parser.ReducedBlanking = parser.Revision < 4U && (blocks[__BASE_INPUT] & __INPUT_DIGITAL) != 0;

    // From revision 4 on the first detailed timing is always the preferred mode.
    // Before, a bit says so.
    parser.PreferredWanted = parser.Revision >= 4U || (blocks[__BASE_FEATURES] & __FEATURE_PREFERRED) != 0;

    __CollectBlocks(&parser, blocks, blockCount < announced ? blockCount : announced);
    __ForEachDescriptor(&parser, __ReadFacts);
    __ReadModes(&parser);
    EdidModesSetVideoCodes(monitorOut, parser.HdmiCodes);
    EdidModesSort(monitorOut);
    return OS_EOK;
}

oserr_t
EdidGetFallback(
    _Out_ EdidMonitor_t* monitorOut)
{
    static const uint8_t ids[] = {
        EDID_MONITOR_MODE_1024X768_60,
        EDID_MONITOR_MODE_800X600_60,
        EDID_MONITOR_MODE_640X480_60
    };

    if (monitorOut == NULL) {
        return OS_EINVALPARAMS;
    }

    memset(monitorOut, 0, sizeof(EdidMonitor_t));
    monitorOut->Signal = EdidSignalDvi;
    for (uint32_t i = 0; i < sizeof(ids); i++) {
        const struct EdidMonitorMode* row = EdidFindMonitorMode(ids[i]);
        EdidTiming_t                  timing;

        if (row == NULL) {
            // Only a table without the mode comes here, which the tests exclude.
            monitorOut->SkippedMonitorModes++;
            continue;
        }
        EdidTimingFromMonitorMode(row, &timing);
        EdidModesAdd(monitorOut, &timing, EdidModeFallback, false);
    }
    EdidModesSetVideoCodes(monitorOut, false);
    EdidModesSort(monitorOut);
    return OS_EOK;
}
