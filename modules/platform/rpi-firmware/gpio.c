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
 * GPIO service: the 8 lines of the firmware's GPIO expander. The requests
 * follow Linux's drivers/gpio/gpio-raspberrypi-exp.c.
 *
 * Every answer has the gpio field first. The firmware writes 0 there when it
 * handled the request, and anything else is an error. Like Linux, the driver
 * decides by that field alone, and not by the answer length or by bit 31 of
 * the tag code (AcceptUnanswered). The buffer code must still be success.
 *
 * What the firmware does with the tag code differs:
 * - The real firmware of a Pi 4 answered set GPIO config with the tag code
 *   left at 0, while it set bit 31 for get GPIO config. RpiPropertyCall
 *   writes one WARNING line per tag for that, and the gpio field decides.
 * - QEMU's raspi4b machine does not implement these tags. It marks them
 *   answered with length 0 and leaves the request bytes alone. The gpio
 *   field then still holds 128 plus the line, so the driver reports an error
 *   on QEMU.
 */

#include "firmware.h"
#include "property.h"

// Direction values of the config tags.
#define __DIRECTION_INPUT  0U
#define __DIRECTION_OUTPUT 1U

// Positions of the values in the GPIO tag buffers.
#define __VALUE_GPIO         0U
#define __VALUE_STATE        1U
#define __VALUE_DIRECTION    1U
#define __VALUE_POLARITY     2U
#define __VALUE_TERMINATION  3U
#define __VALUE_PULL_UP      4U
#define __VALUE_OUTPUT_STATE 5U

// Value buffer sizes in words, as Linux sends them, and the words of each
// answer the driver reads. A shorter answer length is only noted.
#define __STATE_WORDS        2U
#define __GET_CONFIG_WORDS   5U
#define __SET_CONFIG_WORDS   6U
#define __SET_ANSWER_WORDS   1U  // gpio
#define __GET_STATE_ANSWER   2U  // gpio, state
#define __GET_CONFIG_ANSWER  3U  // gpio, direction, polarity

static oserr_t
__Call(
    _In_ RpiFirmware_t*        firmware,
    _In_ RpiPropertyRequest_t* request,
    _In_ const char*           action,
    _In_ uint32_t              line)
{
    RpiFailure_t failure = { RpiFailureNone, 0 };
    oserr_t      oserr;

    // The gpio field alone decides, see the file description. For a get with
    // bit 31 of the tag code clear, a cleared gpio field still means success.
    // A value field the firmware did not write then keeps its request value,
    // which the callers set to 0: the caller gets polarity 0 (normal) from
    // get config and level 0 from get state, as Linux's driver would.
    request->AcceptUnanswered = true;

    oserr = RpiPropertyCall(
        &firmware->Mailbox,
        &firmware->Notes,
        request,
        RPI_MAILBOX_CALL_DEADLINE_US,
        &failure
    );
    if (oserr != OS_EOK) {
        RpiLogFailure(&firmware->LogLimit, firmware->DeviceId, request->Tag, action, line, oserr, &failure);
        return oserr;
    }

    if (request->Value[__VALUE_GPIO] != 0) {
        failure = (RpiFailure_t) { RpiFailureGpioStatus, request->Value[__VALUE_GPIO] };
        RpiLogFailure(&firmware->LogLimit, firmware->DeviceId, request->Tag, action, line, OS_EDEVFAULT, &failure);
        return OS_EDEVFAULT;
    }
    return OS_EOK;
}

static oserr_t
__SetDirection(
    _In_ RpiFirmware_t* firmware,
    _In_ uint32_t       line,
    _In_ bool           output,
    _In_ uint32_t       value)
{
    RpiPropertyRequest_t request = { 0 };
    uint32_t             polarity;
    oserr_t              oserr;

    // Read the configuration first, to keep the polarity the firmware has.
    request.Tag = RPI_TAG_GET_GPIO_CONFIG;
    request.ValueWords = __GET_CONFIG_WORDS;
    request.AnswerWords = __GET_CONFIG_ANSWER;
    request.Value[__VALUE_GPIO] = RPI_GPIO_FIRMWARE_BASE + line;
    oserr = __Call(firmware, &request, "reading the configuration of GPIO line", line);
    if (oserr != OS_EOK) {
        return oserr;
    }
    polarity = request.Value[__VALUE_POLARITY];

    // Then direction, termination off and the level, in one request, so an
    // output never shows the other level.
    request = (RpiPropertyRequest_t) { 0 };
    request.Tag = RPI_TAG_SET_GPIO_CONFIG;
    request.ValueWords = __SET_CONFIG_WORDS;
    request.AnswerWords = __SET_ANSWER_WORDS;
    request.Value[__VALUE_GPIO] = RPI_GPIO_FIRMWARE_BASE + line;
    request.Value[__VALUE_DIRECTION] = output ? __DIRECTION_OUTPUT : __DIRECTION_INPUT;
    request.Value[__VALUE_POLARITY] = polarity;
    request.Value[__VALUE_TERMINATION] = 0;
    request.Value[__VALUE_PULL_UP] = 0;
    request.Value[__VALUE_OUTPUT_STATE] = output ? value : 0;
    return __Call(firmware, &request, "setting the direction of GPIO line", line);
}

oserr_t
RpiGpioSetDirection(
    _In_ RpiFirmware_t* firmware,
    _In_ uint32_t       line,
    _In_ bool           output,
    _In_ uint32_t       value)
{
    oserr_t oserr;

    if (line >= RPI_GPIO_LINE_COUNT || (output && value > 1)) {
        return OS_EINVALPARAMS;
    }

    // Both requests run under one hold of the lock, so no other request can
    // change the line between the read and the write.
    usched_mtx_lock(&firmware->CallLock);
    oserr = __SetDirection(firmware, line, output, value);
    usched_mtx_unlock(&firmware->CallLock);
    return oserr;
}

oserr_t
RpiGpioSetValue(
    _In_ RpiFirmware_t* firmware,
    _In_ uint32_t       line,
    _In_ uint32_t       value)
{
    RpiPropertyRequest_t request = { 0 };
    oserr_t              oserr;

    if (line >= RPI_GPIO_LINE_COUNT || value > 1) {
        return OS_EINVALPARAMS;
    }

    request.Tag = RPI_TAG_SET_GPIO_STATE;
    request.ValueWords = __STATE_WORDS;
    request.AnswerWords = __SET_ANSWER_WORDS;
    request.Value[__VALUE_GPIO] = RPI_GPIO_FIRMWARE_BASE + line;
    request.Value[__VALUE_STATE] = value;

    usched_mtx_lock(&firmware->CallLock);
    oserr = __Call(firmware, &request, "setting the level of GPIO line", line);
    usched_mtx_unlock(&firmware->CallLock);
    return oserr;
}

oserr_t
RpiGpioGetValue(
    _In_  RpiFirmware_t* firmware,
    _In_  uint32_t       line,
    _Out_ uint32_t*      valueOut)
{
    RpiPropertyRequest_t request = { 0 };
    oserr_t              oserr;

    if (line >= RPI_GPIO_LINE_COUNT) {
        return OS_EINVALPARAMS;
    }

    request.Tag = RPI_TAG_GET_GPIO_STATE;
    request.ValueWords = __STATE_WORDS;
    request.AnswerWords = __GET_STATE_ANSWER;
    request.Value[__VALUE_GPIO] = RPI_GPIO_FIRMWARE_BASE + line;

    usched_mtx_lock(&firmware->CallLock);
    oserr = __Call(firmware, &request, "reading GPIO line", line);
    usched_mtx_unlock(&firmware->CallLock);
    if (oserr != OS_EOK) {
        return oserr;
    }
    *valueOut = request.Value[__VALUE_STATE] != 0 ? 1U : 0U;
    return OS_EOK;
}
