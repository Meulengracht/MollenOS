/**
 * Copyright 2017, Philip Meulengracht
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
 *
 * HID core, private part. The items of a report descriptor and the
 * collection tree that the parser builds from them. Only the files of the
 * HID core use this header. A transport uses hid_core.h.
 */

#ifndef __HID_CORE_REPORT_H__
#define __HID_CORE_REPORT_H__

#include <ddk/hid/hid.h>

/* HID Report Type Definitions
 * Contains generic magic constants and definitions */
#define HID_REPORT_TYPE_MAIN                0x0
#define HID_REPORT_TYPE_GLOBAL              0x4
#define HID_REPORT_TYPE_LOCAL               0x8
#define HID_REPORT_TYPE_LONGITEM            0xC

/* HID Report Tag (Main) Definitions
 * Contains generic magic constants and definitions */
#define HID_MAIN_INPUT                      0x80
#define HID_MAIN_OUTPUT                     0x90
#define HID_MAIN_COLLECTION                 0xA0
#define HID_MAIN_FEATURE                    0xB0
#define HID_MAIN_ENDCOLLECTION              0xC0

/* HID Report Tag (Global) Definitions
 * Contains generic magic constants and definitions */
#define HID_GLOBAL_USAGE_PAGE               0x0
#define HID_GLOBAL_LOGICAL_MIN              0x10
#define HID_GLOBAL_LOGICAL_MAX              0x20
#define HID_GLOBAL_PHYSICAL_MIN             0x30
#define HID_GLOBAL_PHYSICAL_MAX             0x40
#define HID_GLOBAL_UNIT_EXPONENT            0x50
#define HID_GLOBAL_UNIT_VALUE               0x60
#define HID_GLOBAL_REPORT_SIZE              0x70
#define HID_GLOBAL_REPORT_ID                0x80
#define HID_GLOBAL_REPORT_COUNT             0x90
#define HID_GLOBAL_PUSH                     0xA0
#define HID_GLOBAL_POP                      0xB0

/* HID Report Tag (Local) Definitions
 * Contains generic magic constants and definitions */
#define HID_LOCAL_USAGE                     0x0
#define HID_LOCAL_USAGE_MIN                 0x10
#define HID_LOCAL_USAGE_MAX                 0x20
#define HID_LOCAL_DESIGN_INDEX              0x30
#define HID_LOCAL_DESIGN_MIN                0x40
#define HID_LOCAL_DESIGN_MAX                0x50
#define HID_LOCAL_STRING_INDEX              0x70
#define HID_LOCAL_STRING_MIN                0x80
#define HID_LOCAL_STRING_MAX                0x90
#define HID_LOCAL_DELIMITER                 0xA0

/* HID Report Usage Pages Definitions
 * Contains generic magic constants and definitions */
#define HID_USAGE_PAGE_UNKNOWN              0x0
#define HID_USAGE_PAGE_GENERIC_PC           0x1 // Generic Desktop (mouse etc)
#define HID_REPORT_USAGE_PAGE_SIMULATION    0x2
#define HID_REPORT_USAGE_PAGE_VR            0x3
#define HID_REPORT_USAGE_PAGE_SPORT         0x4
#define HID_REPORT_USAGE_PAGE_GAME          0x5
#define HID_REPORT_USAGE_PAGE_GENERICDEV    0x6 // Generic Device
#define HID_REPORT_USAGE_PAGE_KEYBOARD      0x7
#define HID_REPORT_USAGE_PAGE_LED           0x8
#define HID_REPORT_USAGE_PAGE_BUTTON        0x9
#define HID_REPORT_USAGE_PAGE_ORDIAL        0xA
#define HID_REPORT_USAGE_PAGE_TELEPHONY     0xB
#define HID_REPORT_USAGE_PAGE_CONSUMER      0xC
#define HID_REPORT_USAGE_PAGE_DIGITIZER     0xD
#define HID_REPORT_USAGE_PAGE_PID           0xF
#define HID_REPORT_USAGE_PAGE_UNICODE       0x10

/* HID Report Usage Definitions
 * Contains generic magic constants and definitions */
#define HID_REPORT_USAGE_POINTER            0x1
#define HID_REPORT_USAGE_MOUSE              0x2
#define HID_REPORT_USAGE_JOYSTICK           0x4
#define HID_REPORT_USAGE_GAMEPAD            0x5
#define HID_REPORT_USAGE_KEYBOARD           0x6
#define HID_REPORT_USAGE_KEYPAD             0x7
#define HID_REPORT_USAGE_X_AXIS             0x30
#define HID_REPORT_USAGE_Y_AXIS             0x31
#define HID_REPORT_USAGE_Z_AXIS             0x32
#define HID_REPORT_USAGE_R_X                0x33
#define HID_REPORT_USAGE_R_Y                0x34
#define HID_REPORT_USAGE_R_Z                0x35
#define HID_REPORT_USAGE_WHEEL              0x38

// Usage of a consumer control collection on the consumer page (0xC).
#define HID_REPORT_USAGE_CONSUMER_CONTROL   0x1

/**
 * HidReportGlobalStats
 * Global state variables that applies to all non-local state
 * items. Only other stats can overwrite the contained stats.
 */
PACKED_TYPESTRUCT(HidReportGlobalStats, {
    uint32_t                        UsagePage;

    int32_t                         LogicalMin;
    int32_t                         LogicalMax;
    uint8_t                         HasLogicalMin;
    uint8_t                         HasLogicalMax;

    int32_t                         PhysicalMin;
    int32_t                         PhysicalMax;
    uint8_t                         HasPhysicalMin;
    uint8_t                         HasPhysicalMax;

    int32_t                         UnitType;
    int32_t                         UnitExponent;

    uint32_t                        ReportSize;
    uint32_t                        ReportId;
    uint8_t                         HasReportId;
    uint32_t                        ReportCount;
});

/**
 * HidReportItemStats
 * Describes an HID-item for which kind of usages, and where in the report (bit index) its data is
 */
typedef struct HidReportItemStats {
    uint32_t Usages[16];
    uint32_t UsageMin;
    uint32_t UsageMax;
    uint32_t BitOffset;
} HidReportItemStats_t;

/**
 * HidReportInputItem
 * List item for an report item. Also contains the above ItemStats.
 */
typedef struct HidReportInputItem {
    unsigned int                    Flags;
    HidReportItemStats_t            LocalState;
} HidReportInputItem_t;

/**
 * HidReportInputItem::Flags
 * Contains definitions and bitfield definitions for HidReportInputItem::Flags
 */
#define REPORT_INPUT_TYPE_CONSTANT          0x0
#define REPORT_INPUT_TYPE_RELATIVE          0x1
#define REPORT_INPUT_TYPE_ABSOLUTE          0x2
#define REPORT_INPUT_TYPE_ARRAY             0x3

/**
 * HidReportCollectionItem
 * Each of these items describe some form of physical input.
 */
typedef struct HidReportCollectionItem {
    int                                 CollectionType;
    uint8_t                             InputType;
    void*                               ItemPointer;
    HidReportGlobalStats_t              Stats;
    struct HidReportCollectionItem*     Link;
} HidReportCollectionItem_t;

/**
 * HidReportCollectionItem::Type
 * Contains definitions and bitfield definitions for HidReportCollectionItem::Type
 */
#define HID_TYPE_COLLECTION                 0x0
#define HID_TYPE_INPUT                      0x1
#define HID_TYPE_OUTPUT                     0x2
#define HID_TYPE_FEATURE                    0x3

/**
 * HIDReportCollection
 * Represents a collection of hid-items that each describe some form of input.
 */
typedef struct HIDReportCollection {
    size_t                           UsagePage;
    size_t                           Usage;

    struct HIDReportCollection*      Parent;
    HidReportCollectionItem_t*       Childs;
} HidReportCollection_t;

/**
 * @brief Frees a collection tree from the parser, with all its items.
 *
 * @param collection Root of the tree. May be NULL.
 */
__EXTERN void
HidReportCollectionDestroy(
    _In_ HidReportCollection_t* collection);

/**
 * @brief Tells whether a top-level collection of the device is a keyboard or a
 * keypad.
 *
 * @param state State with a parsed descriptor.
 * @return 1 for a keyboard, else 0.
 */
__EXTERN int
HIDStateIsKeyboard(
    _In_ HIDState_t* state);

#endif //!__HID_CORE_REPORT_H__
