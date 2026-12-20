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
 * Display service: tells the firmware to stop driving the display, so the
 * display driver of Vali can program the scaler, the pixel valves and HDMI.
 * deviced sends the request for the driver of the scaler, after it checked
 * that this driver may ask.
 */

#include <ddk/time.h>
#include <ddk/utils.h>

#include "firmware.h"
#include "property.h"

// Tells whether a failed call still counts as an accepted display stop.
// Linux sends this tag with no buffer and checks only the buffer code of the
// answer (rpi_firmware_property_list in drivers/firmware/raspberrypi.c). It
// reads neither the tag code nor the answer length. RpiPropertyRead sets the
// two reasons below only after it found buffer code 0x80000000 (success), so
// the buffer code was success for both. Each of the two answers is written
// once as a WARNING line. Every other reason stays a failure.
static bool
__DisplayStopAccepted(
    _In_ RpiFirmware_t*      firmware,
    _In_ uint32_t            tag,
    _In_ const RpiFailure_t* failure)
{
    switch (failure->Reason) {
        case RpiFailureNotAnswered:
            // The firmware of a Pi 4 leaves bit 31 of the tag code clear.
            if (RpiLogFirstTime(&firmware->Notes, tag, RpiNoteTagNotAnswered)) {
                WARNING("RPI-FW %u: display stop tag 0x%08x has tag code 0x%08x (bit 31 clear), "
                    "accepted as only the buffer code decides", firmware->DeviceId, tag, failure->Detail);
            }
            return true;
        case RpiFailureLongAnswer:
            // The firmware of a CM5 answers with 4 bytes the request has no
            // room for. Nothing past the empty value buffer is read.
            if (RpiLogFirstTime(&firmware->Notes, tag, RpiNoteLongAnswer)) {
                WARNING("RPI-FW %u: display stop tag 0x%08x answered %u bytes with room for 0, "
                    "accepted as only the buffer code decides", firmware->DeviceId, tag, failure->Detail);
            }
            return true;
        default:
            return false;
    }
}

oserr_t
RpiFirmwareStopDisplay(
    _In_ RpiFirmware_t* firmware)
{
    RpiPropertyRequest_t request = { .Tag = RPI_TAG_NOTIFY_DISPLAY_DONE };
    RpiFailure_t         failure = { RpiFailureNone, 0 };
    uint64_t             startUs;
    uint64_t             elapsedMs;
    uint32_t             heldBack;
    oserr_t              oserr;

    // The tag has no values, as Linux sends it, and the driver reads nothing
    // from the answer. The buffer code alone decides, see
    // __DisplayStopAccepted.
    request.ValueWords = 0;
    request.AnswerWords = 0;

    // The firmware may take long to answer when it has a picture up, so this
    // call has its own deadline, RPI_MAILBOX_DISPLAY_STOP_DEADLINE_US (see
    // mailbox.h). CallLock stays held for the whole wait, so other GPIO and
    // clock requests wait behind it. The time is taken after the lock, so
    // the NOTICE line below shows how long the firmware itself took.
    usched_mtx_lock(&firmware->CallLock);
    startUs = DDKGetTimeUs(OSTimeSource_MONOTONIC);
    oserr = RpiPropertyCall(
        &firmware->Mailbox,
        &firmware->Notes,
        &request,
        RPI_MAILBOX_DISPLAY_STOP_DEADLINE_US,
        &failure
    );
    elapsedMs = (DDKGetTimeUs(OSTimeSource_MONOTONIC) - startUs) / 1000U;
    if (oserr != OS_EOK && __DisplayStopAccepted(firmware, request.Tag, &failure)) {
        oserr = OS_EOK;
    }
    if (oserr == OS_EOK) {
        // Written for every answered stop. The display driver sends the stop
        // once when it starts, and a board log then shows how long the
        // firmware took to answer it.
        NOTICE("RPI-FW %u: the firmware answered display stop tag 0x%08x after %u ms",
            firmware->DeviceId, request.Tag, (uint32_t)elapsedMs);
    } else {
        // A buffer code other than success is a refused tag: firmware for
        // BCM2712 answers an unknown tag with 0x80000001. That is a failed
        // request for the display driver, as is a transport failure. One
        // line says which of the two it was.
        if (RpiLogShouldWrite(&firmware->LogLimit, request.Tag, 0, (uint32_t)failure.Reason, &heldBack)) {
            ERROR("RPI-FW %u: display stop tag 0x%08x %s: %s (0x%x), error %u, %u repeats not logged",
                firmware->DeviceId, request.Tag, RpiPropertyTagRefused(&failure) ? "refused" : "failed",
                RpiFailureText(failure.Reason), failure.Detail, oserr, heldBack);
        }
    }
    usched_mtx_unlock(&firmware->CallLock);
    return oserr;
}
