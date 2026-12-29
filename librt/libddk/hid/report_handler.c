/**
 * MollenOS
 *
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
 * HID common: the report handler. It compares each input report with the one
 * before it and sends key, button and pointer events for what changed.
 */

//#define __TRACE

#include "report.h"
#include <ddk/utils.h>
#include <os/keycodes.h>
#include <stdlib.h>
#include <string.h>

static uint8_t __KeyboardKeyCode(uint32_t usage)
{
    if (usage >= 0x04 && usage <= 0x1D) {
        return (uint8_t)(VK_A + usage - 0x04);
    }
    if (usage >= 0x3A && usage <= 0x45) {
        return (uint8_t)(VK_F1 + usage - 0x3A);
    }
    switch (usage) {
        case 0x1E: return VK_1; case 0x1F: return VK_2; case 0x20: return VK_3;
        case 0x21: return VK_4; case 0x22: return VK_5; case 0x23: return VK_6;
        case 0x24: return VK_7; case 0x25: return VK_8; case 0x26: return VK_9;
        case 0x27: return VK_0; case 0x28: return VK_ENTER; case 0x29: return VK_ESCAPE;
        case 0x2A: return VK_BACK; case 0x2B: return VK_TAB; case 0x2C: return VK_SPACE;
        case 0x2D: return VK_HYPHEN; case 0x2E: return VK_EQUAL; case 0x2F: return VK_LBRACKET;
        case 0x30: return VK_RBRACKET; case 0x31: return VK_BACKSLASH; case 0x33: return VK_SEMICOLON;
        case 0x34: return VK_APOSTROPHE; case 0x35: return VK_BACKTICK; case 0x36: return VK_COMMA;
        case 0x37: return VK_DOT; case 0x38: return VK_SLASH; case 0x39: return VK_CAPSLOCK;
        case 0x4F: return VK_RIGHT; case 0x50: return VK_LEFT; case 0x51: return VK_DOWN;
        case 0x52: return VK_UP; case 0x53: return VK_NUMLOCK;
        case 0xE0: return VK_LCONTROL; case 0xE1: return VK_LSHIFT; case 0xE2: return VK_LALT;
        case 0xE3: return VK_LWIN; case 0xE4: return VK_RCONTROL; case 0xE5: return VK_RSHIFT;
        case 0xE6: return VK_RALT; case 0xE7: return VK_RWIN;
        default: return VK_INVALID;
    }
}

static uint16_t __KeyboardModifier(uint32_t usage)
{
    switch (usage) {
        case 0xE0: return VK_MODIFIER_LCTRL; case 0xE1: return VK_MODIFIER_LSHIFT;
        case 0xE2: return VK_MODIFIER_LALT; case 0xE4: return VK_MODIFIER_RCTRL;
        case 0xE5: return VK_MODIFIER_RSHIFT; case 0xE6: return VK_MODIFIER_RALT;
        default: return 0;
    }
}

static int64_t __SignExtend(uint64_t value, uint32_t bits)
{
    if (bits == 0 || bits >= 64) {
        return (int64_t)value;
    }
    if (value & (UINT64_C(1) << (bits - 1))) {
        value |= UINT64_MAX << bits;
    }
    return (int64_t)value;
}

/**
 * Retrieves a value from a buffer by the given bit-offset and the for a certain
 * number of bits, the extracted value will be treated unsigned
 */
static uint64_t __ExtractValue(
        _In_ const uint8_t* buffer,
        _In_ uint32_t       bitOffset,
        _In_ uint32_t       numBits,
        _In_ size_t         bufferBits)
{
    uint64_t value = 0;
    uint32_t i = 0;
    uint32_t offset = bitOffset;

    if (numBits == 0 || numBits > 64) {
        return 0;
    }
    if ((uint64_t)bitOffset + numBits > bufferBits) {
        return 0;
    }

    while (i < numBits) {
        uint32_t bits = 8 - (offset % 8);
        uint32_t remaining = numBits - i;
        uint64_t mask;
        if (bits > remaining) {
            bits = remaining;
        }
        mask = bits == 64 ? UINT64_MAX : ((UINT64_C(1) << bits) - 1);
        value |= (((uint64_t)buffer[offset / 8] >> (offset % 8)) & mask) << i;
        i += bits;
        offset += bits;
    }
    return value;
}

struct ReportHandleContext {
    HidReportCollectionItem_t* CollectionItem;
    HidReportInputItem_t*      InputItem;
    union {
        struct {
            int16_t rel_x;
            int16_t rel_y;
            int16_t rel_z;
        } PointerEvent;
        struct {
            uint8_t  keycode;
            uint16_t modifiers;
        } ButtonEvent;
    } EventData;
};

static void __HandleInputUsageGenericPc(
        _In_ struct ReportHandleContext* context,
        _In_ int                         usage,
        _In_ uint64_t                    oldValue,
        _In_ uint64_t                    value,
        _In_ uint32_t                    numberOfValueBits)
{
    TRACE("__HandleInputUsageGenericPc(usage=%i, oldValue=0x%" PRIxIN ", value=%" PRIxIN ", length=%u)",
          usage, oldValue, value, numberOfValueBits);

    switch (usage) {
        // Calculating Device Bounds
        // Resolution = (Logical Maximum � Logical Minimum) /
        // ((Physical Maximum � Physical Minimum) * (10 Unit Exponent))

        // If physical min/max is not defined or are 0,
        // we set them to be logical min/max

        // Grid updates like x, y or z coordinates have changed, or the wheel was turned.
        case HID_REPORT_USAGE_X_AXIS:
        case HID_REPORT_USAGE_Y_AXIS:
        case HID_REPORT_USAGE_Z_AXIS:
        case HID_REPORT_USAGE_WHEEL: {
            int64_t relativeValue;

            // If the value is absolute, we want to
            // make sure we calculate the relative
            if (context->InputItem->Flags == REPORT_INPUT_TYPE_ABSOLUTE) {
                // Negative logical ranges are encoded as signed values, so both
                // sides must be sign-extended before subtracting, otherwise a
                // crossing of the sign boundary produces a bogus large delta.
                if (context->CollectionItem->Stats.LogicalMin < 0) {
                    relativeValue = __SignExtend(value, numberOfValueBits) -
                                    __SignExtend(oldValue, numberOfValueBits);
                }
                else {
                    relativeValue = (int64_t)value - (int64_t)oldValue;
                }
            }
            else {
                relativeValue = __SignExtend(value, numberOfValueBits);
            }

            if (relativeValue != 0) {
                char* debugAxis;
                if (usage == HID_REPORT_USAGE_X_AXIS) {
                    debugAxis = "X";
                    context->EventData.PointerEvent.rel_x = (int16_t)(relativeValue & 0xFFFF);
                }
                else if (usage == HID_REPORT_USAGE_Y_AXIS) {
                    debugAxis = "Y";
                    context->EventData.PointerEvent.rel_y = (int16_t)(relativeValue & 0xFFFF);
                }
                else { // HID_REPORT_USAGE_Z_AXIS or HID_REPORT_USAGE_WHEEL
                    // rel_z is how far the wheel was turned since the last report, with
                    // the sign that the device reports. Positive is away from the user.
                    // The Z axis uses rel_z as well. When one input item has both, the
                    // last one that is not 0 counts.
                    debugAxis = usage == HID_REPORT_USAGE_WHEEL ? "Wheel" : "Z";
                    context->EventData.PointerEvent.rel_z = (int16_t)(relativeValue & 0xFFFF);
                }

                TRACE("%s-Change: %i (Original 0x%x, Old 0x%x, LogMax %i)",
                      debugAxis, (int32_t)relativeValue, (uint32_t)value, (uint32_t)oldValue,
                      context->CollectionItem->Stats.LogicalMax);
            }

        } break;

        default: break;
    }
}

static void __HandleInputItem(
        _In_ HIDState_t*                state,
        _In_ HidReportCollectionItem_t* collectionItem)
{
    size_t                     i;
    uint32_t                   offset;
    uint32_t                   length;
    HidReportInputItem_t*      inputItem;
    const uint8_t*             previousData;
    const uint8_t*             data;
    struct ReportHandleContext context = { 0 };
    TRACE("__HandleInputItem(state=0x%" PRIxIN ", collectionItem=0x%" PRIxIN ")",
          state, collectionItem);

    inputItem = (HidReportInputItem_t*)collectionItem->ItemPointer;
    // Sanitize the type of input, if we are constant, it's padding
    if (inputItem->Flags == REPORT_INPUT_TYPE_CONSTANT) {
        return;
    }

    // HIDStateHandleReport copied the report into Report, padded with zeros
    // to ReportLength bytes.
    data         = state->Report;
    previousData = state->PreviousReport;

    // If report-ids are active, we must make sure this data-packet
    // is actually for this report. Report ID 0 is valid, so use the
    // parser state instead of UUID_INVALID as the sentinel.
    if (collectionItem->Stats.HasReportId) {
        uint8_t reportId = data[0];
        if (reportId != (uint8_t)collectionItem->Stats.ReportId) {
            return;
        }
    }

    // Extract some of the state variables for parsing
    offset = inputItem->LocalState.BitOffset;
    if (collectionItem->Stats.HasReportId) {
        offset += 8;
    }
    length = collectionItem->Stats.ReportSize;

    // initialize context before handling
    context.CollectionItem = collectionItem;
    context.InputItem = inputItem;
    if ((uint64_t)offset + length > (uint64_t)state->ReportLength * 8ULL) {
        return;
    }

    for (i = 0; i < collectionItem->Stats.ReportCount; i++, offset += length) {
        uint64_t value    = __ExtractValue(data, offset, length, (size_t)state->ReportLength * 8);
        uint64_t oldValue = state->InputState == HID_INPUT_STARTED ?
            __ExtractValue(previousData, offset, length, (size_t)state->ReportLength * 8) : 0;

        if ((uint64_t)offset + length > (uint64_t)state->ReportLength * 8ULL) {
            break;
        }

        // We cant expect this to be correct though, it might be 0
        int usage = i < 16 ? inputItem->LocalState.Usages[i] : 0;
        if (usage == 0 && inputItem->LocalState.UsageMax >= inputItem->LocalState.UsageMin) {
            usage = (int)(inputItem->LocalState.UsageMin + i);
        }

        // Take action based on the type of input
        // currently we only handle generic pc input devices
        switch (collectionItem->Stats.UsagePage) {
            case HID_USAGE_PAGE_GENERIC_PC: {
                __HandleInputUsageGenericPc(&context, usage, oldValue, value, length);
            } break;

            // Describes keyboard or keypad events
            // See values in hid_keycodes.h
            case HID_REPORT_USAGE_PAGE_KEYBOARD: {
                if (value != oldValue) {
                        uint32_t keyUsage = inputItem->Flags == REPORT_INPUT_TYPE_ARRAY ?
                            (uint32_t)(value != 0 ? value : oldValue) : (uint32_t)usage;
                    uint8_t keycode = __KeyboardKeyCode(keyUsage);
                    uint16_t modifiers = __KeyboardModifier(keyUsage);

                    // The line of the first report names the first key in it.
                    if (state->InputState == HID_INPUT_WAITING &&
                        state->FirstKeyUsage == 0 && value != 0) {
                        state->FirstKeyUsage = keyUsage;
                    }

                    if (keycode != VK_INVALID) {
                        if (value == 0) {
                            modifiers |= VK_MODIFIER_RELEASED;
                        }
                        TRACE("HID %u: key 0x%x %s, usage 0x%x, modifiers 0x%x",
                              state->DeviceId, keycode, value != 0 ? "down" : "up",
                              keyUsage, modifiers);
                        state->Events.Button(state->Events.Context, keycode, modifiers);
                    }
                }
            } break;

            // Generic button event (Mouse)
            // Possible values go through 1..65535 (determined by logical min/max)
            case HID_REPORT_USAGE_PAGE_BUTTON: {
                // Check against old values if any changes are neccessary
                if (value == oldValue) {
                    break;
                }

                // Ok, so if we have multiple buttons (an array)
                // we will use the logical min & max to find out which
                // button id this is
                TRACE("Button %u: %u", i, (uint32_t)value);

                // Possible types are: Keyboard, keypad, mouse, gamepad or joystick
                switch (collectionItem->InputType) {
                    // Mouse button event
                    case HID_INPUT_TYPE_MOUSE: {
                        if (usage < 1 || usage > 8) {
                            break;
                        }
                        uint8_t button;
                        if (usage == 1) {
                            button = VK_LBUTTON;
                        } else if (usage == 2) {
                            button = VK_RBUTTON;
                        } else if (usage == 3) {
                            button = VK_MBUTTON;
                        } else {
                            button = (uint8_t)(VK_RBUTTON + usage - 2);
                        }
                        uint16_t modifiers = value ? 0 : VK_MODIFIER_RELEASED;
                        TRACE("HID %u: button 0x%x %s", state->DeviceId, button,
                              value != 0 ? "down" : "up");
                        state->Events.Button(state->Events.Context, button, modifiers);
                    } break;

                    // Gamepad button event
                    case HID_INPUT_TYPE_GAMEPAD: {

                    } break;

                    // Joystick button event
                    case HID_INPUT_TYPE_JOYSTICK: {

                    } break;

                    // Ignore the rest of the input-types
                    default:
                        break;
                }
            } break;

            // Consumer, this is device-specific
            case HID_REPORT_USAGE_PAGE_CONSUMER: {
                // Virtual box sends me 0x238 which means AC Pan
                // which actually is a kind of scrolling
                // From the HID Usage Table Specs:
                // Sel - Set the horizontal offset of the display in the document.
            } break;

            // We don't handle rest of usage-pages, but should be ok
            default: {
                TRACE("Usage Page 0x%x (Input Type 0x%x), Usage 0x%x, Value 0x%x",
                      collectionItem->Stats.UsagePage, collectionItem->InputType, usage, (uint32_t)value);
            } break;
        }
    }

    // Create a new input report
    if (collectionItem->InputType == HID_INPUT_TYPE_MOUSE &&
        (context.EventData.PointerEvent.rel_x || context.EventData.PointerEvent.rel_y ||
         context.EventData.PointerEvent.rel_z)) {
        TRACE("HID %u: pointer x=%i, y=%i, z=%i", state->DeviceId,
              context.EventData.PointerEvent.rel_x, context.EventData.PointerEvent.rel_y,
              context.EventData.PointerEvent.rel_z);
        state->Events.Cursor(
            state->Events.Context,
            0,
            context.EventData.PointerEvent.rel_x,
            context.EventData.PointerEvent.rel_y,
            context.EventData.PointerEvent.rel_z
        );

        // The first event with a z value logs one line, so that a normal build
        // shows that the wheel works.
        if (state->FirstWheelValue == 0 && context.EventData.PointerEvent.rel_z != 0) {
            state->FirstWheelValue = context.EventData.PointerEvent.rel_z;
            DEBUG("HID %u: first wheel event, z %i", state->DeviceId, state->FirstWheelValue);
        }
    }
}

static int
__HandleCollection(
        _In_ HIDState_t*            state,
        _In_ HidReportCollection_t* reportCollection)
{
    HidReportCollectionItem_t* itr;
    int                        calls = 0;
    TRACE("__HandleCollection(state=0x%" PRIxIN ", reportCollection=0x%" PRIxIN ")",
          state, reportCollection);

    if (!reportCollection) {
        return 0;
    }

    itr = reportCollection->Childs;
    while (itr != NULL) {
        switch (itr->CollectionType) {
            // Collections inside collections must be parsed recursively, so handle them
            case HID_TYPE_COLLECTION: {
                // Recursive parser for sub-collections
                calls += __HandleCollection(state, (HidReportCollection_t*)itr->ItemPointer);
            } break;

            // Input reports are interesting, that means we have an input event
            case HID_TYPE_INPUT: {
                __HandleInputItem(state, itr);
                calls++;
            } break;

            // For now we don't handle feature-reports
            // output reports are not handled here, but never should
            default:
                break;
        }
        itr = itr->Link;
    }
    return calls;
}

// Logs the line of the first input report of a device, once. For a keyboard
// it names the first key usage the report holds.
static void
__LogFirstReport(
    _In_ HIDState_t* state,
    _In_ size_t      length)
{
    if (!HIDStateIsKeyboard(state)) {
        DEBUG("HID %u: first input report, %" PRIuIN " bytes", state->DeviceId, length);
    } else if (state->FirstKeyUsage != 0) {
        DEBUG("HID %u: first input report, %" PRIuIN " bytes, key usage 0x%x",
              state->DeviceId, length, state->FirstKeyUsage);
    } else {
        DEBUG("HID %u: first input report, %" PRIuIN " bytes, no key", state->DeviceId, length);
    }
}

oserr_t
HIDStateHandleReport(
    _In_ HIDState_t*    state,
    _In_ const uint8_t* report,
    _In_ size_t         length)
{
    uint8_t* previous;

    if (state->Collection == NULL || state->ReportLength == 0) {
        return OS_ENOENT;
    }
    if (report == NULL || length == 0) {
        return OS_EINVALPARAMS;
    }

    // The handler reads ReportLength bytes. A shorter report, for example one
    // of several reports with IDs, reads as zeros past its end, as in Linux's
    // hid_report_raw_event. Bytes past ReportLength are not read.
    if (length > state->ReportLength) {
        length = state->ReportLength;
    }
    memcpy(state->Report, report, length);
    memset(state->Report + length, 0, state->ReportLength - length);

    // A descriptor without input items gives no events and keeps no report.
    if (!__HandleCollection(state, state->Collection)) {
        return OS_EOK;
    }

    // This report is the one the next report is compared with. The buffers
    // trade places, so nothing is copied twice.
    previous = state->PreviousReport;
    state->PreviousReport = state->Report;
    state->Report = previous;

    if (state->InputState == HID_INPUT_WAITING) {
        __LogFirstReport(state, length);
        state->InputState = HID_INPUT_STARTED;
    }
    return OS_EOK;
}
