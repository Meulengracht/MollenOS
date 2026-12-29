/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * HID core. The part of a HID driver that does not depend on how reports
 * travel: it parses a report descriptor and turns input reports into key,
 * button and pointer events. A transport driver gets the report descriptor
 * and the input reports from its bus, gives them to the core, and says where
 * the events go. The core knows nothing of the bus.
 *
 * Use by a transport, in this order:
 * 1. HIDStateInitialize, with the device ID and the event functions.
 * 2. HIDStateParseDescriptor, with the report descriptor read from the device.
 * 3. HIDStateDescribe for the start line of the device.
 * 4. HIDStateHandleReport for each input report.
 * 5. HIDStateDestroy when the device goes away.
 */

#ifndef __HID_COMMON_H__
#define __HID_COMMON_H__

#include <os/osdefs.h>

struct HIDReportCollection;

/**
 * @brief The kind of input that a collection of the report descriptor
 * describes. HID_INPUT_TYPE_NONE is a collection of another kind.
 */
enum HIDInputType {
    HID_INPUT_TYPE_NONE,
    HID_INPUT_TYPE_MOUSE,
    HID_INPUT_TYPE_JOYSTICK,
    HID_INPUT_TYPE_GAMEPAD,
    HID_INPUT_TYPE_KEYBOARD,
    HID_INPUT_TYPE_KEYPAD
};

/**
 * @brief Where the events of a device go. The core calls these functions
 * while it handles a report, on the thread that called HIDStateHandleReport.
 *
 * Button: a key or a button changed. keyCode is a VK_ code from
 *         os/keycodes.h. modifiers holds VK_MODIFIER_ flags, with
 *         VK_MODIFIER_RELEASED for a release.
 * Cursor: the pointer moved or its wheel was turned. x, y and z are relative.
 *         z is the wheel, and positive is away from the user. flags is 0.
 * Context: passed as the first argument of both.
 */
typedef struct HIDEvents {
    void  (*Button)(void* context, uint8_t keyCode, uint16_t modifiers);
    void  (*Cursor)(void* context, uint16_t flags, int16_t x, int16_t y, int16_t z);
    void* Context;
} HIDEvents_t;

/**
 * @brief Whether the first input report of a device has been handled. The
 * core logs one line when it is, and nothing for later reports. Until then
 * there is no previous report to compare with.
 */
enum HIDInputState {
    HID_INPUT_WAITING, // No input report has been handled yet.
    HID_INPUT_STARTED  // The first report was handled and its line logged.
};

/**
 * @brief The core state of one HID device. A transport embeds one per device
 * and changes it only through the functions below.
 *
 * DeviceId names the device in log lines ("HID <id>: ...").
 * Collection is the root of the parsed report descriptor. Its children are
 * the top-level collections of the descriptor.
 * ReportLength is the length in bytes of the longest input report, with its
 * report ID. InputReportCount is the number of different input reports.
 * Report and PreviousReport hold ReportLength bytes each: the report that is
 * being handled, and the last one that was handled (once InputState is
 * HID_INPUT_STARTED). A key or button event comes when a value differs
 * between the two.
 * FirstKeyUsage is the first key usage seen in the first report, for its line.
 * FirstWheelValue is the z value of the first event that had one, for its line.
 * It is 0 until then.
 */
typedef struct HIDState {
    uuid_t                      DeviceId;
    HIDEvents_t             Events;
    struct HIDReportCollection* Collection;
    size_t                      ReportLength;
    uint32_t                    InputReportCount;
    uint8_t*                    Report;
    uint8_t*                    PreviousReport;
    enum HIDInputState          InputState;
    uint32_t                    FirstKeyUsage;
    int16_t                     FirstWheelValue;
} HIDState_t;

/**
 * @brief Prepares the state of a device.
 *
 * @param state State to prepare.
 * @param deviceId ID of the device, used in log lines.
 * @param events Where the events of the device go. Both functions must be set.
 *               The structure is copied.
 */
__EXTERN void
HIDStateInitialize(
    _In_ HIDState_t*        state,
    _In_ uuid_t             deviceId,
    _In_ const HIDEvents_t* events);

/**
 * @brief Parses the report descriptor of the device. On success the core
 * holds the collections, ReportLength and InputReportCount, and room for two
 * reports. A descriptor without input reports parses with a ReportLength of
 * 0, and HIDStateHandleReport then refuses every report.
 *
 * @param state State from HIDStateInitialize, without a parsed descriptor.
 * @param descriptor The report descriptor as the device sent it.
 * @param length Length of descriptor in bytes.
 * @return OS_EOK on success, OS_EINVALPARAMS for a cut-off descriptor, or
 *         OS_EOOM when memory for the reports could not be allocated. The
 *         core holds no descriptor on failure.
 */
__EXTERN oserr_t
HIDStateParseDescriptor(
    _In_ HIDState_t*    state,
    _In_ const uint8_t* descriptor,
    _In_ size_t         length);

/**
 * @brief Writes what the device is for its start line: the top-level
 * collections by their usages, then the input reports, for example
 * "keyboard, 1 report, up to 8 bytes" or "pointer + consumer control,
 * 2 reports, up to 4 bytes". A collection that is not a keyboard, a pointer
 * or a consumer control is written as "other" with its usage page and usage.
 *
 * @param core State with a parsed descriptor.
 * @param text Receives the description. Always ends with a zero byte, and is
 *             cut off when it does not fit.
 * @param size Size of text in bytes. Must be at least 1.
 */
__EXTERN void
HIDStateDescribe(
    _In_  HIDState_t* state,
    _Out_ char*       text,
    _In_  size_t      size);

/**
 * @brief Lists the input type of each top-level collection that has one, in
 * the order of the descriptor.
 *
 * @param state State with a parsed descriptor.
 * @param types Receives up to capacity types.
 * @param capacity Number of entries in types.
 * @return The number of types written.
 */
__EXTERN size_t
HIDStateInputTypes(
    _In_  HIDState_t*        state,
    _Out_ enum HIDInputType* types,
    _In_  size_t             capacity);

/**
 * @brief Handles one input report and sends its events. A report that uses
 * report IDs starts with its ID. A report shorter than ReportLength is
 * handled as if the missing bytes were 0, and bytes past ReportLength are
 * not read. The first report of the device logs one debug line, with the
 * first key usage in it for a keyboard. The first event with a z value logs
 * one debug line too. Other reports log nothing above trace level.
 *
 * @param state State with a parsed descriptor.
 * @param report The report bytes. Must be readable for length bytes.
 * @param length Length of the report in bytes.
 * @return OS_EOK when the report was handled, OS_EINVALPARAMS for an empty
 *         report, or OS_ENOENT when the descriptor has no input report.
 */
__EXTERN oserr_t
HIDStateHandleReport(
    _In_ HIDState_t*    state,
    _In_ const uint8_t* report,
    _In_ size_t         length);

/**
 * @brief Frees what HIDStateParseDescriptor allocated. The state can be
 * parsed again afterwards.
 *
 * @param state State to clean up. A state without a descriptor is left as is.
 */
__EXTERN void
HIDStateDestroy(
    _In_ HIDState_t* state);

#endif //!__HID_COMMON_H__
