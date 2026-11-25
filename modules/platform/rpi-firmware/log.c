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
 * Failure texts and the rate-limited error log. Logging is a system call
 * (OSSysLogWrite), so it is safe while a GPIO or clock request is handled.
 */

#include <ddk/time.h>
#include <ddk/utils.h>

#include "log.h"

const char*
RpiFailureText(
    _In_ enum RpiFailureReason reason)
{
    switch (reason) {
        case RpiFailureNone:           return "no failure";
        case RpiFailureNoSlot:         return "every message slot waits for a late answer";
        case RpiFailureWriteDeadline:  return "write mailbox stayed full";
        case RpiFailureAnswerDeadline: return "no answer before the deadline";
        case RpiFailureWrongAnswer:    return "answer for another channel or buffer";
        case RpiFailureParseError:     return "firmware could not parse the request";
        case RpiFailureBufferCode:     return "unknown buffer code";
        case RpiFailureNotAnswered:    return "tag not answered";
        case RpiFailureShortAnswer:    return "answer shorter than expected";
        case RpiFailureLongAnswer:     return "answer longer than the buffer";
        case RpiFailureGpioStatus:     return "firmware did not clear the gpio field";
        case RpiFailureClockMismatch:  return "answer names another clock";
        case RpiFailureClockMissing:   return "firmware has no such clock";
        case RpiFailureClockUnchanged: return "clock kept its old state";
        default:                       return "unknown failure";
    }
}

bool
RpiLogFirstTime(
    _In_ RpiLogNotes_t*        notes,
    _In_ uint32_t              tag,
    _In_ enum RpiFailureReason reason)
{
    for (uint32_t i = 0; i < notes->Count; i++) {
        if (notes->Tags[i] == tag && notes->Reasons[i] == reason) {
            return false;
        }
    }
    if (notes->Count == RPI_LOG_NOTE_COUNT) {
        return false;
    }
    notes->Tags[notes->Count] = tag;
    notes->Reasons[notes->Count] = reason;
    notes->Count++;
    return true;
}

bool
RpiLogShouldWrite(
    _In_  RpiLogLimit_t*        limit,
    _In_  uint32_t              tag,
    _In_  uint32_t              target,
    _In_  enum RpiFailureReason reason,
    _Out_ uint32_t*             heldBackOut)
{
    uint64_t now = DDKGetTimeUs(OSTimeSource_MONOTONIC);

    if (limit->Used && limit->Tag == tag && limit->Target == target && limit->Reason == reason &&
        now - limit->LastUs < RPI_LOG_REPEAT_INTERVAL_US) {
        limit->HeldBack++;
        return false;
    }

    *heldBackOut = limit->HeldBack;
    limit->Used = true;
    limit->Tag = tag;
    limit->Target = target;
    limit->Reason = reason;
    limit->LastUs = now;
    limit->HeldBack = 0;
    return true;
}

void
RpiLogFailure(
    _In_ RpiLogLimit_t*      limit,
    _In_ uuid_t              deviceId,
    _In_ uint32_t            tag,
    _In_ const char*         action,
    _In_ uint32_t            target,
    _In_ oserr_t             status,
    _In_ const RpiFailure_t* failure)
{
    uint32_t heldBack;

    if (!RpiLogShouldWrite(limit, tag, target, failure->Reason, &heldBack)) {
        return;
    }

    // One line per failure. The system log cuts lines at about 128
    // characters, so the count of held back lines goes last.
    ERROR("RPI-FW %u: %s %u failed: %s (0x%x), tag 0x%08x, error %u, %u repeats not logged",
        deviceId, action, target, RpiFailureText(failure->Reason), failure->Detail, tag, status, heldBack);
}
