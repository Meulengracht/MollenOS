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
 * I2C HID events: the key, button and pointer events of the HID core go to
 * every subscriber of the input contract (contracts/input.gr), and stat
 * answers the input types of a device. The USB HID driver does the same in
 * its own functions.c and main.c. The few lines are not shared: the HID
 * core may not name the contract, and a library of its own for two calls
 * would be larger than they are.
 */

#include <ddk/utils.h>
#include <gracht/server.h>

#include <ctt_input_service_server.h>

#include "i2c-hid.h"

extern gracht_server_t* __crt_get_module_server(void);

// With no subscriber, gracht sends the event to nobody.
static void
__SendButton(
    _In_ void*    context,
    _In_ uint8_t  keyCode,
    _In_ uint16_t modifiers)
{
    I2CHidDevice_t* device = context;

    ctt_input_event_button_event_all(
        __crt_get_module_server(),
        device->DeviceId,
        keyCode,
        modifiers
    );
}

static void
__SendCursor(
    _In_ void*    context,
    _In_ uint16_t flags,
    _In_ int16_t  x,
    _In_ int16_t  y,
    _In_ int16_t  z)
{
    I2CHidDevice_t* device = context;

    ctt_input_event_cursor_event_all(
        __crt_get_module_server(),
        device->DeviceId,
        flags,
        x,
        y,
        z
    );
}

void
I2CHidEventsFor(
    _In_  I2CHidDevice_t* device,
    _Out_ HIDEvents_t*    events)
{
    events->Button = __SendButton;
    events->Cursor = __SendCursor;
    events->Context = device;
}

// The input types of the HID core as input contract types.
static enum ctt_input_type
__InputType(
    _In_ enum HIDInputType type)
{
    switch (type) {
        case HID_INPUT_TYPE_MOUSE:    return CTT_INPUT_TYPE_MOUSE;
        case HID_INPUT_TYPE_JOYSTICK: return CTT_INPUT_TYPE_JOYSTICK;
        case HID_INPUT_TYPE_GAMEPAD:  return CTT_INPUT_TYPE_GAMEPAD;
        case HID_INPUT_TYPE_KEYBOARD: return CTT_INPUT_TYPE_KEYBOARD;
        case HID_INPUT_TYPE_KEYPAD:   return CTT_INPUT_TYPE_KEYPAD;
        default:                      return CTT_INPUT_TYPE_INVALID;
    }
}

void
ctt_input_stat_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId)
{
    enum HIDInputType types[16];
    size_t            count;
    int               result;

    // One stats event per top-level collection with an input type. A
    // device that does not run, or has no such collection, gets one with an
    // invalid type, so the client always gets an answer.
    if (I2CHidDeviceInputTypes(deviceId, &types[0], SIZEOF_ARRAY(types), &count) != OS_EOK || count == 0) {
        result = ctt_input_event_stats_single(__crt_get_module_server(), message->client, deviceId,
                                              CTT_INPUT_TYPE_INVALID);
        if (result) {
            ERROR("HID %u: sending the stats event failed: %i", deviceId, result);
        }
        return;
    }

    for (size_t i = 0; i < count; i++) {
        result = ctt_input_event_stats_single(__crt_get_module_server(), message->client, deviceId,
                                              __InputType(types[i]));
        if (result) {
            ERROR("HID %u: sending the stats event failed: %i", deviceId, result);
            return;
        }
    }
}
