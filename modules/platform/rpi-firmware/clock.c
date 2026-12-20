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
 * Clock service: the clocks the firmware controls, by firmware clock id.
 * The clock numbers of the clock contract are these ids, passed through
 * unchanged.
 */

#include <ddk/utils.h>

#include "firmware.h"
#include "property.h"

// Positions of the values in the clock tag buffers. The value buffer has
// three words as in Linux's clk-raspberrypi.c: {id, state or rate,
// disable_turbo}. The answer carries the first two.
#define __VALUE_CLOCK         0U
#define __VALUE_STATE         1U
#define __VALUE_RATE          1U
#define __VALUE_DISABLE_TURBO 2U
#define __CLOCK_WORDS         3U
#define __ANSWER_WORDS        2U

// Bits of the clock state word.
#define __STATE_ON      0x1U
#define __STATE_MISSING 0x2U

static bool
__ValidClock(
    _In_ uint32_t clock)
{
    return clock >= RPI_CLOCK_FIRST_ID && clock <= RPI_CLOCK_LAST_ID;
}

// Runs one clock request and checks the parts every clock answer shares: the
// clock id, and for the state tags the "does not exist" bit. CallLock must
// be held.
static oserr_t
__Call(
    _In_ RpiFirmware_t*        firmware,
    _In_ RpiPropertyRequest_t* request,
    _In_ const char*           action,
    _In_ uint32_t              clock)
{
    RpiFailure_t failure = { RpiFailureNone, 0 };
    bool         stateTag = request->Tag == RPI_TAG_GET_CLOCK_STATE || request->Tag == RPI_TAG_SET_CLOCK_STATE;
    oserr_t      oserr;

    request->ValueWords = __CLOCK_WORDS;
    request->AnswerWords = __ANSWER_WORDS;
    request->Value[__VALUE_CLOCK] = clock;
    request->Value[__VALUE_DISABLE_TURBO] = 0;

    oserr = RpiPropertyCall(
        &firmware->Mailbox,
        &firmware->Notes,
        request,
        RPI_MAILBOX_CALL_DEADLINE_US,
        &failure
    );
    if (oserr != OS_EOK) {
        RpiLogFailure(&firmware->LogLimit, firmware->DeviceId, request->Tag, action, clock, oserr, &failure);
        return oserr;
    }

    if (request->Value[__VALUE_CLOCK] != clock) {
        failure = (RpiFailure_t) { RpiFailureClockMismatch, request->Value[__VALUE_CLOCK] };
        RpiLogFailure(&firmware->LogLimit, firmware->DeviceId, request->Tag, action, clock, OS_EPROTOCOL, &failure);
        return OS_EPROTOCOL;
    }

    if (stateTag && (request->Value[__VALUE_STATE] & __STATE_MISSING)) {
        failure = (RpiFailure_t) { RpiFailureClockMissing, request->Value[__VALUE_STATE] };
        RpiLogFailure(&firmware->LogLimit, firmware->DeviceId, request->Tag, action, clock, OS_ENOENT, &failure);
        return OS_ENOENT;
    }
    return OS_EOK;
}

oserr_t
RpiClockGetEnabled(
    _In_  RpiFirmware_t* firmware,
    _In_  uint32_t       clock,
    _Out_ bool*          enabledOut)
{
    RpiPropertyRequest_t request = { .Tag = RPI_TAG_GET_CLOCK_STATE };
    oserr_t              oserr;

    if (!__ValidClock(clock)) {
        return OS_EINVALPARAMS;
    }

    usched_mtx_lock(&firmware->CallLock);
    oserr = __Call(firmware, &request, "reading the state of clock", clock);
    usched_mtx_unlock(&firmware->CallLock);
    if (oserr != OS_EOK) {
        return oserr;
    }
    
    *enabledOut = (request.Value[__VALUE_STATE] & __STATE_ON) != 0;
    return OS_EOK;
}

oserr_t
RpiClockSetEnabled(
    _In_ RpiFirmware_t* firmware,
    _In_ uint32_t       clock,
    _In_ bool           enabled)
{
    RpiPropertyRequest_t request = { .Tag = RPI_TAG_SET_CLOCK_STATE };
    oserr_t              oserr;

    if (!__ValidClock(clock)) {
        return OS_EINVALPARAMS;
    }

    // The "does not exist" bit must be clear in a request.
    request.Value[__VALUE_STATE] = enabled ? __STATE_ON : 0;

    usched_mtx_lock(&firmware->CallLock);
    oserr = __Call(firmware, &request, "switching clock", clock);
    if (oserr != OS_EOK) {
        // __Call logs the failure.
        usched_mtx_unlock(&firmware->CallLock);
        return oserr;
    }

    // Linux reads no state back here. Its clock driver notes that the
    // firmware does not really stop a clock that is switched off, so an
    // answer with the old state is shown once and is not an error.
    if (((request.Value[__VALUE_STATE] & __STATE_ON) != 0) != enabled) {
        if (RpiLogFirstTime(&firmware->Notes, request.Tag, RpiNoteClockUnchanged)) {
            NOTICE("RPI-FW %u: clock %u answered state 0x%x after switching it %s", firmware->DeviceId, clock,
                request.Value[__VALUE_STATE], enabled ? "on" : "off");
        }
    }
    usched_mtx_unlock(&firmware->CallLock);
    return OS_EOK;
}

oserr_t
RpiClockGetRate(
    _In_  RpiFirmware_t* firmware,
    _In_  uint32_t       clock,
    _Out_ uint64_t*      rateOut)
{
    RpiPropertyRequest_t request = { .Tag = RPI_TAG_GET_CLOCK_RATE };
    oserr_t              oserr;

    if (!__ValidClock(clock)) {
        return OS_EINVALPARAMS;
    }

    usched_mtx_lock(&firmware->CallLock);
    oserr = __Call(firmware, &request, "reading the rate of clock", clock);
    usched_mtx_unlock(&firmware->CallLock);
    if (oserr != OS_EOK) {
        return oserr;
    }
    *rateOut = request.Value[__VALUE_RATE];
    return OS_EOK;
}

// Reads the rate, and sets it only when the clock runs slower than minimum.
// That is two firmware calls at most, 40 ms with RPI_MAILBOX_CALL_DEADLINE_US,
// which fits deviced's 100 ms for the request. CallLock must be held, so no
// other request changes the clock between the read and the set.
static oserr_t
__SetMinRate(
    _In_  RpiFirmware_t* firmware,
    _In_  uint32_t       clock,
    _In_  uint32_t       minimum,
    _Out_ uint64_t*      rateOut)
{
    RpiPropertyRequest_t request = { .Tag = RPI_TAG_GET_CLOCK_RATE };
    RpiFailure_t         failure;
    oserr_t              oserr;

    oserr = __Call(firmware, &request, "reading the rate of clock", clock);
    if (oserr != OS_EOK) {
        // __Call logs the failure.
        return oserr;
    }

    // Fast enough already. Nothing is written, and the clock keeps its rate.
    if (request.Value[__VALUE_RATE] >= minimum) {
        *rateOut = request.Value[__VALUE_RATE];
        return OS_EOK;
    }

    request = (RpiPropertyRequest_t) { .Tag = RPI_TAG_SET_CLOCK_RATE };
    request.Value[__VALUE_RATE] = minimum;
    oserr = __Call(firmware, &request, "raising the rate of clock", clock);
    if (oserr != OS_EOK) {
        // __Call logs the failure.
        return oserr;
    }

    // The answer carries the rate the firmware set. Linux does not read it.
    // Here it decides, because the caller relies on the clock running at
    // the asked rate or faster. A clock the firmware does not have ends here
    // as well, with rate 0.
    if (request.Value[__VALUE_RATE] < minimum) {
        failure = (RpiFailure_t) { RpiFailureRateTooLow, request.Value[__VALUE_RATE] };
        RpiLogFailure(&firmware->LogLimit, firmware->DeviceId, request.Tag, "raising the rate of clock", clock,
            OS_EDEVFAULT, &failure);
        return OS_EDEVFAULT;
    }
    *rateOut = request.Value[__VALUE_RATE];
    return OS_EOK;
}

oserr_t
RpiClockSetMinRate(
    _In_  RpiFirmware_t* firmware,
    _In_  uint32_t       clock,
    _In_  uint64_t       minimum,
    _Out_ uint64_t*      rateOut)
{
    oserr_t oserr;

    // The firmware takes a rate as one 32-bit word. A minimum of 0 asks for
    // nothing, so it is a broken request.
    if (!__ValidClock(clock) || minimum == 0 || minimum > UINT32_MAX) {
        return OS_EINVALPARAMS;
    }

    usched_mtx_lock(&firmware->CallLock);
    oserr = __SetMinRate(firmware, clock, (uint32_t)minimum, rateOut);
    usched_mtx_unlock(&firmware->CallLock);
    {
        // TEMPORARY board capture (run 4 of 2026-12-20), not part of the driver.
        bool    enabled = false;
        oserr_t stateStatus = RpiClockGetEnabled(firmware, clock, &enabled);

        NOTICE("snap [rate request] firmware clock %u: %s (status %u) after a minimum of %llu Hz (status %u)",
            clock, enabled ? "on" : "off", stateStatus, (unsigned long long)minimum, oserr);
    }
    return oserr;
}
